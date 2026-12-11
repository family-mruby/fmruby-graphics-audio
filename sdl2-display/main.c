/**
 * @file main.c
 * @brief SDL2 display process for Family mruby.
 *        Receives framebuffer from FreeRTOS process via shared memory,
 *        renders to SDL2 window, captures input events and sends via socket,
 *        plays audio from shared memory ring buffer.
 *
 *        This process has NO FreeRTOS dependency and NO SIGALRM interference.
 */
#define _POSIX_C_SOURCE 200112L
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <semaphore.h>

/* Shared header with FreeRTOS process */
#include "shm_display.h"
/* HID event definitions */
#include "fmrb_hid_event.h"

static volatile int g_running = 1;
static fmrb_shm_t *g_shm = NULL;
static int g_shm_fd = -1;
static sem_t *g_sem_frame = SEM_FAILED;
static int g_input_fd = -1;  /* Socket to send input events */

static SDL_Window *g_window = NULL;
static SDL_Renderer *g_renderer = NULL;
static SDL_Texture *g_texture = NULL;
static SDL_AudioDeviceID g_audio_device = 0;
/* Size of the texture (= the frame being shown). The renderer's logical size
 * follows it, so the window keeps its size and SDL reports mouse positions in
 * frame coordinates whatever the frame size and the window size. */
static int g_tex_w = 0;
static int g_tex_h = 0;

/* RGB332 to RGB888 lookup table */
static uint8_t g_rgb332_to_rgb888[256 * 3];

static void init_rgb332_lut(void) {
    for (int i = 0; i < 256; i++) {
        int r = (i >> 5) & 0x07;
        int g = (i >> 2) & 0x07;
        int b = (i >> 0) & 0x03;
        g_rgb332_to_rgb888[i * 3 + 0] = (r * 255) / 7;
        g_rgb332_to_rgb888[i * 3 + 1] = (g * 255) / 7;
        g_rgb332_to_rgb888[i * 3 + 2] = (b * 255) / 3;
    }
}

/* ----- Signal handler ----- */
static void signal_handler(int sig) {
    (void)sig;
    g_running = 0;
}

/* ----- Shared memory setup ----- */
static int setup_shm(void) {
    /* Clean up stale SHM and semaphores from previous runs.
     * With ipc:host, /dev/shm persists across container restarts. */
    shm_unlink(FMRB_SHM_NAME);
    sem_unlink(FMRB_SEM_FRAME_NAME);

    /* Wait for FreeRTOS process to create shared memory, and to size it:
     * mapping past the end of a shorter object faults on the first read. */
    printf("[sdl2-display] Waiting for shared memory (SHM layout %d, %zu bytes)...\n",
           FMRB_SHM_LAYOUT_VERSION, sizeof(fmrb_shm_t));
    int size_warned = 0;
    while (g_running) {
        if (g_shm_fd < 0) g_shm_fd = shm_open(FMRB_SHM_NAME, O_RDWR, 0666);
        if (g_shm_fd >= 0) {
            struct stat st;
            if (fstat(g_shm_fd, &st) == 0 && (size_t)st.st_size >= sizeof(fmrb_shm_t)) break;
            if (fstat(g_shm_fd, &st) == 0 && st.st_size > 0 && !size_warned) {
                /* An older graphics-audio makes a smaller object (layout 1
                 * is 307,2xx bytes of frames). Keep waiting: it may still be
                 * sizing a new one, and a rebuilt graphics-audio fixes it. */
                fprintf(stderr, "[sdl2-display] shared memory is %ld bytes, layout %d needs %zu: "
                        "graphics-audio may be built from an older shm_display.h "
                        "(rebuild it: rake build:linux in fmruby-graphics-audio)\n",
                        (long)st.st_size, FMRB_SHM_LAYOUT_VERSION, sizeof(fmrb_shm_t));
                size_warned = 1;
            }
        }
        usleep(200000); /* 200ms */
    }
    if (!g_running) return -1;

    g_shm = (fmrb_shm_t *)mmap(NULL, sizeof(fmrb_shm_t),
                                 PROT_READ | PROT_WRITE, MAP_SHARED,
                                 g_shm_fd, 0);
    if (g_shm == MAP_FAILED) {
        fprintf(stderr, "[sdl2-display] mmap failed: %s\n", strerror(errno));
        return -1;
    }

    /* Wait for FreeRTOS process to freshly initialize SHM (magic value).
     * This avoids reading stale data from a previous run. */
    printf("[sdl2-display] Waiting for FreeRTOS initialization...\n");
    uint32_t warned_magic = 0;
    while (g_running && g_shm->ready_magic != FMRB_SHM_READY_MAGIC) {
        uint32_t m = g_shm->ready_magic;
        if (m != 0 && m != warned_magic) {
            /* Say once per value what is wrong, then keep waiting: restarting
             * the stack with a matching graphics-audio clears it. */
            fprintf(stderr, "[sdl2-display] ERROR: shared memory magic 0x%08x is not SHM layout %d "
                    "(0x%08x)%s. graphics-audio and this image were built from different "
                    "shm_display.h: rebuild the one that is older "
                    "(docker compose build sdl2-display / rake build:linux)\n",
                    m, FMRB_SHM_LAYOUT_VERSION, FMRB_SHM_READY_MAGIC,
                    m == FMRB_SHM_LEGACY_MAGIC_V1 ? " but layout 1" : "");
            warned_magic = m;
        }
        usleep(100000);
    }
    if (!g_running) return -1;
    if (g_shm->layout_version != FMRB_SHM_LAYOUT_VERSION ||
        g_shm->shm_size != (uint32_t)sizeof(fmrb_shm_t)) {
        fprintf(stderr, "[sdl2-display] ERROR: shared memory says layout %u, %u bytes; "
                "this image is layout %d, %zu bytes. Rebuild the older side.\n",
                g_shm->layout_version, g_shm->shm_size,
                FMRB_SHM_LAYOUT_VERSION, sizeof(fmrb_shm_t));
        return -1;
    }

    /* Open frame semaphore */
    while (g_running) {
        g_sem_frame = sem_open(FMRB_SEM_FRAME_NAME, 0);
        if (g_sem_frame != SEM_FAILED) break;
        usleep(100000);
    }
    if (!g_running) return -1;

    printf("[sdl2-display] Shared memory connected: %dx%d, %d-bit (SHM layout %d)\n",
           g_shm->display_width, g_shm->display_height, g_shm->color_depth,
           FMRB_SHM_LAYOUT_VERSION);
    return 0;
}

/* ----- Input socket setup (non-blocking, single attempt) ----- */
static int try_connect_input_socket(void) {
    if (g_input_fd >= 0) return 0; /* Already connected */

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, FMRB_INPUT_SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        g_input_fd = fd;
        printf("[sdl2-display] Input socket connected\n");
        return 0;
    }

    close(fd);
    return -1;
}

/* Send an already-framed packet ([type][len16][payload]) to the input socket */
static void send_raw_input(const uint8_t *packet, size_t n) {
    if (g_input_fd < 0) return;

    ssize_t sent;
    do {
        sent = send(g_input_fd, packet, n, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    if (sent < 0 && (errno == EPIPE || errno == ECONNRESET)) {
        printf("[sdl2-display] Input socket disconnected\n");
        close(g_input_fd);
        g_input_fd = -1;
    }
}

static void send_input_event(uint8_t type, const void *data, uint16_t len) {
    uint8_t packet[256];
    if (3 + (size_t)len > sizeof(packet)) return;

    packet[0] = type;
    packet[1] = (uint8_t)(len & 0xFF);
    packet[2] = (uint8_t)((len >> 8) & 0xFF);
    if (data && len > 0) {
        memcpy(packet + 3, data, len);
    }
    send_raw_input(packet, 3 + len);
}

/* ----- Synthetic input injection (agent/CI) -----
 * A Unix DGRAM socket accepts pre-framed HID packets (same wire format as
 * send_input_event) and forwards them into the normal input stream, so
 * synthetic events are serialized with real SDL input. Sender:
 * family-mruby/tools/fmrb_input.py */
static int g_inject_fd = -1;

static void setup_inject_socket(void) {
    g_inject_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (g_inject_fd < 0) return;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, FMRB_INJECT_SOCKET_PATH, sizeof(addr.sun_path) - 1);
    unlink(FMRB_INJECT_SOCKET_PATH);
    if (bind(g_inject_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[sdl2-display] inject socket bind failed: %s\n",
                strerror(errno));
        close(g_inject_fd);
        g_inject_fd = -1;
        return;
    }
    printf("[sdl2-display] Inject socket ready: %s\n", FMRB_INJECT_SOCKET_PATH);
}

static void drain_inject_events(void) {
    if (g_inject_fd < 0) return;

    uint8_t packet[256];
    for (int i = 0; i < 32; i++) {  /* bound per loop iteration */
        ssize_t n = recv(g_inject_fd, packet, sizeof(packet), 0);
        if (n < 0) break;  /* EAGAIN: no more datagrams */
        if (n < 3) continue;
        uint16_t len = (uint16_t)packet[1] | ((uint16_t)packet[2] << 8);
        if ((ssize_t)(3 + len) != n) continue;  /* malformed frame */
        send_raw_input(packet, (size_t)n);
    }
}

/* ----- SDL2 audio callback ----- */
static void audio_callback(void *userdata, Uint8 *stream, int len) {
    (void)userdata;
    fmrb_shm_t *shm = g_shm;
    if (!shm) {
        memset(stream, 0, len);
        return;
    }

    int16_t *out = (int16_t *)stream;
    int total_samples = len / sizeof(int16_t);
    uint32_t ring_size = FMRB_SHM_AUDIO_RING_SIZE * 2;
    uint32_t rp = shm->audio_read_pos;
    int filled = 0;

    while (filled < total_samples) {
        if (rp == shm->audio_write_pos) {
            /* Ring empty, fill rest with silence */
            memset(&out[filled], 0, (total_samples - filled) * sizeof(int16_t));
            break;
        }
        out[filled++] = shm->audio_ring[rp];
        rp = (rp + 1) % ring_size;
    }

    shm->audio_read_pos = rp;
}

/* (Re)create the texture for a frame of w x h. The window is left alone: the
 * logical size scales the frame into it, the base screen and the 640x360
 * high-resolution screen alike. */
static int ensure_texture(int w, int h) {
    if (g_texture && w == g_tex_w && h == g_tex_h) return 0;
    if (g_texture) SDL_DestroyTexture(g_texture);
    g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_RGB24,
                                  SDL_TEXTUREACCESS_STREAMING, w, h);
    if (!g_texture) {
        fprintf(stderr, "[sdl2-display] SDL_CreateTexture failed: %s\n", SDL_GetError());
        g_tex_w = g_tex_h = 0;
        return -1;
    }
    SDL_RenderSetLogicalSize(g_renderer, w, h);
    if (g_tex_w != 0) {
        printf("[sdl2-display] frame size %dx%d (was %dx%d)\n", w, h, g_tex_w, g_tex_h);
    }
    g_tex_w = w;
    g_tex_h = h;
    return 0;
}

/* A position SDL reports (logical, i.e. frame coordinates) kept inside the
 * frame: the letterbox around it maps outside. */
static uint16_t clamp_coord(int v, int limit) {
    if (v < 0) return 0;
    if (limit > 0 && v >= limit) return (uint16_t)(limit - 1);
    return (uint16_t)v;
}

/* ----- SDL2 setup ----- */
static int setup_sdl2(void) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) < 0) {
        fprintf(stderr, "[sdl2-display] SDL_Init failed: %s\n", SDL_GetError());
        return -1;
    }

    uint16_t w = g_shm->display_width;
    uint16_t h = g_shm->display_height;
    uint8_t sx = g_shm->scaling_x > 0 ? g_shm->scaling_x : 2;
    uint8_t sy = g_shm->scaling_y > 0 ? g_shm->scaling_y : 2;

    g_window = SDL_CreateWindow("Family mruby",
                                SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                w * sx, h * sy,
                                SDL_WINDOW_RESIZABLE);
    if (!g_window) {
        fprintf(stderr, "[sdl2-display] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return -1;
    }

    g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_ACCELERATED);
    if (!g_renderer) {
        /* Headless runs (SDL_VIDEODRIVER=dummy, used by the agent/CI
         * screenshot flow) have no accelerated driver; fall back to the
         * software renderer. */
        g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!g_renderer) {
        fprintf(stderr, "[sdl2-display] SDL_CreateRenderer failed: %s\n", SDL_GetError());
        return -1;
    }

    if (ensure_texture(w, h) < 0) return -1;

    /* Setup audio */
    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = FMRB_SHM_AUDIO_SAMPLE_RATE;
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 256;  /* Small buffer for low latency (~16ms at 15720Hz) */
    want.callback = audio_callback;

    g_audio_device = SDL_OpenAudioDevice(NULL, 0, &want, &have,
                                          SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (g_audio_device == 0) {
        fprintf(stderr, "[sdl2-display] Warning: Audio device failed: %s\n", SDL_GetError());
        /* Continue without audio */
    } else {
        SDL_PauseAudioDevice(g_audio_device, 0);
        printf("[sdl2-display] Audio: %d Hz, %d channels\n", have.freq, have.channels);
    }

    SDL_ShowCursor(SDL_DISABLE);

    printf("[sdl2-display] SDL2 initialized: %dx%d (window %dx%d)\n",
           w, h, w * sx, h * sy);
    return 0;
}

/* The JIS mode keys (half/full-width, katakana) do not survive X11, and the
 * simulator stops pretending they do.
 *
 * What the logs showed, over three attempts at rebuilding a usable press:
 *
 *   mode key sc=53 down repeat=0     <- the press arrives
 *   mode key sc=53 down repeat=1     <- and then X11 believes the key is held
 *   mode key sc=53 down repeat=1        down FOREVER: auto-repeat, ~30 ms apart
 *   ...                                 for as long as ten seconds
 *   mode key sc=53 up                <- a release, arriving only when the
 *                                       window loses focus (both keys at once)
 *
 * The release never comes back on its own, so every later press of the key
 * arrives as repeat=1 - byte for byte identical to the auto-repeat around it.
 * There is no information left to tell a press from the noise: rebuilding the
 * release made the second press vanish into the repeat filter, and accepting
 * repeats made the mode flip back and forth on its own.
 *
 * So these two keys are dropped here, with one line saying so. A USB keyboard
 * on the device reports them like any other key and the firmware handles them
 * correctly - this is the X11 path only. In the simulator, Ctrl+Space toggles
 * kana input and the on-screen indicator can be clicked; both are unaffected,
 * as is the injection path used by the test scripts.
 */
static int is_jis_mode_key(int scancode) {
    return scancode == SDL_SCANCODE_GRAVE ||          /* 0x35 half/full-width */
           scancode == SDL_SCANCODE_INTERNATIONAL2;   /* 0x88 katakana */
}

static void send_key(int type, const SDL_Keysym *keysym) {
    hid_keyboard_event_t kbd;
    kbd.scancode = (uint8_t)keysym->scancode;
    kbd.keycode = (uint8_t)(keysym->sym & 0xFF);
    /* The low byte carries Shift and Ctrl; Alt is folded into the bits SDL
     * leaves unused there (fmrb_hid_event.h, HID_KBD_MOD_*). */
    uint8_t mod = (uint8_t)(keysym->mod & (KMOD_SHIFT | KMOD_CTRL));
    if (keysym->mod & KMOD_LALT) mod |= HID_KBD_MOD_LALT;
    if (keysym->mod & KMOD_RALT) mod |= HID_KBD_MOD_RALT;
    kbd.modifier = mod;
    send_input_event(type, &kbd, sizeof(kbd));
}

/* ----- Process SDL events and send as HID -----
 * Mouse positions: with a logical size set, SDL reports button and motion
 * positions in frame coordinates already (the window can be any size, and the
 * frame changes size with the screen mode). */
static void process_sdl_events(void) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_QUIT:
            g_running = 0;
            break;

        case SDL_KEYDOWN:
        case SDL_KEYUP:
            if (is_jis_mode_key(event.key.keysym.scancode)) {
                if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                    fprintf(stderr, "[sdl2-display] the JIS mode keys do not "
                            "work under X11 (sc=%d ignored) -- use Ctrl+Space "
                            "or click the mode indicator\n",
                            event.key.keysym.scancode);
                }
                break;
            }
            if (event.type == SDL_KEYDOWN && event.key.repeat) {
                break;
            }
            send_key(event.type == SDL_KEYDOWN ? HID_EVENT_KEY_DOWN
                                               : HID_EVENT_KEY_UP,
                     &event.key.keysym);
            break;

        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP: {
            hid_mouse_button_event_t mouse;
            mouse.button = event.button.button;
            mouse.state = (event.type == SDL_MOUSEBUTTONDOWN) ? 1 : 0;
            mouse.x = clamp_coord(event.button.x, g_tex_w);
            mouse.y = clamp_coord(event.button.y, g_tex_h);
            send_input_event(HID_EVENT_MOUSE_BUTTON, &mouse, sizeof(mouse));
            break;
        }

        case SDL_MOUSEWHEEL: {
            /* SDL reports notches, with y positive away from the user, which
               is the sign the rest of the system uses. Flipped input (a
               trackpad set to natural scrolling) arrives pre-flipped in
               event.wheel.direction; honour it so the machine agrees with the
               desktop it is running on. Horizontal wheels are not carried. */
            int delta = event.wheel.y;
            if (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
                delta = -delta;
            }
            if (delta != 0) {
                int mx = 0, my = 0;
                float lx = 0.0f, ly = 0.0f;
                SDL_GetMouseState(&mx, &my);   /* window coordinates */
                SDL_RenderWindowToLogical(g_renderer, mx, my, &lx, &ly);
                hid_mouse_wheel_event_t wheel;
                wheel.delta = (int8_t)(delta > 127 ? 127 : (delta < -127 ? -127 : delta));
                wheel.x = clamp_coord((int)lx, g_tex_w);
                wheel.y = clamp_coord((int)ly, g_tex_h);
                send_input_event(HID_EVENT_MOUSE_WHEEL, &wheel, sizeof(wheel));
            }
            break;
        }

        case SDL_MOUSEMOTION: {
            static uint32_t last_motion_ms = 0;
            uint32_t now = SDL_GetTicks();
            if (now - last_motion_ms >= 66) { /* ~15 Hz throttle */
                last_motion_ms = now;
                hid_mouse_motion_event_t motion;
                motion.x = clamp_coord(event.motion.x, g_tex_w);
                motion.y = clamp_coord(event.motion.y, g_tex_h);
                send_input_event(HID_EVENT_MOUSE_MOTION, &motion, sizeof(motion));
            }
            break;
        }

        default:
            break;
        }
    }
}

/* ----- Render one frame from SHM to SDL2 ----- */
static void render_frame(void) {
    /* Read from the buffer that was just written (write_index was swapped) */
    uint32_t read_buf = g_shm->write_index & 1;
    /* Actually we read from the opposite of write_index (the completed buffer) */
    read_buf = read_buf ^ 1;

    /* The frame's own size: the screen changes size with the screen mode. */
    int w = g_shm->frame_width[read_buf];
    int h = g_shm->frame_height[read_buf];
    if (w <= 0 || h <= 0 || (size_t)w * (size_t)h > FMRB_SHM_FRAMEBUF_SIZE) return;
    if (ensure_texture(w, h) < 0) return;

    const uint8_t *src = g_shm->framebuf[read_buf];

    /* Convert RGB332 to RGB888 and update texture */
    uint8_t *pixels;
    int pitch;
    if (SDL_LockTexture(g_texture, NULL, (void **)&pixels, &pitch) == 0) {
        for (int y = 0; y < h; y++) {
            uint8_t *dst_row = pixels + y * pitch;
            const uint8_t *src_row = src + y * w;
            for (int x = 0; x < w; x++) {
                uint8_t c = src_row[x];
                dst_row[x * 3 + 0] = g_rgb332_to_rgb888[c * 3 + 0];
                dst_row[x * 3 + 1] = g_rgb332_to_rgb888[c * 3 + 1];
                dst_row[x * 3 + 2] = g_rgb332_to_rgb888[c * 3 + 2];
            }
        }
        SDL_UnlockTexture(g_texture);
    }

    SDL_RenderClear(g_renderer);
    SDL_RenderCopy(g_renderer, g_texture, NULL, NULL);
    SDL_RenderPresent(g_renderer);
}

/* ----- Main ----- */
int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    /* Disable stdout buffering for Docker log visibility */
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    printf("[sdl2-display] Starting SDL2 display process\n");

    init_rgb332_lut();

    /* Step 1: Connect to shared memory */
    if (setup_shm() < 0) {
        fprintf(stderr, "[sdl2-display] Failed to setup shared memory\n");
        return 1;
    }

    /* Step 2: Initialize SDL2 */
    if (setup_sdl2() < 0) {
        fprintf(stderr, "[sdl2-display] Failed to initialize SDL2\n");
        return 1;
    }

    /* Signal FreeRTOS process that we're ready (before input socket,
     * which is created by FreeRTOS side after display init completes) */
    g_shm->display_initialized = 1;
    printf("[sdl2-display] Ready - signaled FreeRTOS process\n");

    /* Step 3: Try to connect input socket (will retry in main loop) */
    try_connect_input_socket();

    /* Step 4: Open the synthetic-input injection socket (agent/CI) */
    setup_inject_socket();

    /* Main loop */
    while (g_running) {
        /* Check for shutdown from FreeRTOS side */
        if (g_shm->shutdown_requested) {
            g_running = 0;
            break;
        }

        /* Process SDL events */
        process_sdl_events();

        /* Forward injected synthetic events */
        drain_inject_events();

        /* Wait for new frame (with timeout to keep event processing responsive) */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 16000000; /* 16ms timeout */
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }

        if (sem_timedwait(g_sem_frame, &ts) == 0) {
            /* New frame available */
            render_frame();
        }

        /* Try to connect/reconnect input socket if not connected */
        try_connect_input_socket();
    }

    /* Cleanup */
    printf("[sdl2-display] Shutting down...\n");

    if (g_shm) g_shm->shutdown_requested = 1;

    if (g_audio_device) {
        SDL_PauseAudioDevice(g_audio_device, 1);
        SDL_CloseAudioDevice(g_audio_device);
    }
    if (g_texture) SDL_DestroyTexture(g_texture);
    if (g_renderer) SDL_DestroyRenderer(g_renderer);
    if (g_window) SDL_DestroyWindow(g_window);
    SDL_Quit();

    if (g_input_fd >= 0) close(g_input_fd);
    if (g_inject_fd >= 0) {
        close(g_inject_fd);
        unlink(FMRB_INJECT_SOCKET_PATH);
    }
    if (g_sem_frame != SEM_FAILED) sem_close(g_sem_frame);
    if (g_shm) munmap(g_shm, sizeof(fmrb_shm_t));
    if (g_shm_fd >= 0) close(g_shm_fd);

    printf("[sdl2-display] Stopped.\n");
    return 0;
}
