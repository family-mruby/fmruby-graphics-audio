#include "audio_task.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "audio_handler.h"
#include "audio_latency.h"
#include "apu_if.h"
#include "apu_helper.h"
#include "nsf_player.h"
#include "fmsq_player.h"
#include "fmrb_wav.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

static const char *TAG = "audio_task";
static volatile int task_running = 1;

void audio_task_stop(void) {
    task_running = 0;
}

#define NTSC_SAMPLE 262

/* NES APU CPU clock (NTSC) */
#define APU_CPU_CLOCK 1789773

/*
 * Shared state: NSF and FMSQ players.
 * These are accessed from audio_task (60Hz tick) and from
 * audio_handler commands (note_on, nsf_play, etc.) which run
 * on the message_handler_task. Since commands only set flags
 * or pointers atomically, no mutex is needed.
 */
static nsf_player_t *g_nsf_player = NULL;
/* One FMSQ player per APU instance: g_fmsq_players[0]=MAIN (mixed with
 * NSF), g_fmsq_players[1]=SUB (mixed with note_on/off SE). The two run
 * independently so a BGM on MAIN can play concurrently with a short
 * FMSQ SE on SUB. */
static fmsq_player_t *g_fmsq_players[2] = { NULL, NULL };

/* ------------------------------------------------------------------ */
/* WAV playback (play_wav): one clip mixed on top of the APU           */
/* ------------------------------------------------------------------ */
/*
 * Unlike the players above, this one does need a mutex. They are only ever
 * handed a pointer or a flag, but starting a clip FREES the buffer the mix
 * loop is reading from, so the two have to be kept apart. The lock is held
 * only around the swap and the per-frame mix, both of which are short.
 *
 * The clip is read whole rather than streamed: these are notification sounds
 * and short spoken lines, and a reader task feeding a ring would be a second
 * timing loop to keep in step with the APU's. FMRB_WAV_MAX_BYTES (2 MB) is
 * about 60 s at 16 kHz. An IMA-ADPCM file (the bundled voices) stays
 * compressed in that buffer and is decoded a sample at a time as it is mixed
 * (fmrb_wav.c).
 */
static uint8_t *g_wav_buf = NULL;      /* owns the file read in */
static fmrb_wav_stream_t g_wav_stream; /* reads g_wav_buf */
static SemaphoreHandle_t g_wav_lock = NULL;

/* Created once, before the task loop starts feeding frames. Until then the
 * lock helpers are no-ops, which is correct: nothing can be playing yet. */
static void wav_init(void) {
    if (!g_wav_lock) g_wav_lock = xSemaphoreCreateMutex();
}

static void wav_lock(void) {
    if (g_wav_lock) xSemaphoreTake(g_wav_lock, portMAX_DELAY);
}

static void wav_unlock(void) {
    if (g_wav_lock) xSemaphoreGive(g_wav_lock);
}

static void wav_release_locked(void) {
    fmrb_wav_stream_stop(&g_wav_stream);
    if (g_wav_buf) {
        apuemu_free(g_wav_buf);
        g_wav_buf = NULL;
    }
}

/* ---- Output settings: mute and volume (fmruby-core doc/reference/audio_output.md) ------
 *
 * A speaker's mute switch and volume knob: everything upstream runs as usual,
 * and the frame on its way to the output is scaled (or replaced by silence)
 * just before it is written. Kept on this board's flash so the boot beep,
 * played before the core connects, follows the last settings the core sent. */
/* One name per platform, like display_conf_*: the simulator writes its file
 * into the same flash/ tree the ESP32 storage image is built from, and the
 * board must not boot with the simulator's settings. */
#ifdef CONFIG_IDF_TARGET_LINUX
#define AUDIO_OUTPUT_PATH "flash/etc/audio_output_linux.txt"
#else
#define AUDIO_OUTPUT_PATH "/flash/etc/audio_output_esp32.txt"
#endif

static volatile bool g_out_silent = false;
static volatile uint32_t g_out_gain_q16 = 65536;   /* 65536 = unity */
static fmrb_audio_output_cmd_t g_out_saved;          /* what the file holds */

/* A level in tenths of a dB as a gain. Unity at the top: a gain above 1
 * would only clip, so a level above 0 dB is held there. */
static uint32_t gain_q16(int16_t db_x10) {
    if (db_x10 >= 0) return 65536;
    return (uint32_t)(65536.0f * powf(10.0f, (float)db_x10 / 200.0f) + 0.5f);
}

static void audio_output_apply(const fmrb_audio_output_cmd_t *out) {
    g_out_gain_q16 = gain_q16(out->level_db_x10);
    g_out_silent = out->muted || out->volume == 0;
}

static void audio_output_load(void) {
    FILE *f = fopen(AUDIO_OUTPUT_PATH, "r");
    if (!f) return;  /* Nothing saved yet: full level, unmuted, as before */
    int m = 0, v = 0, d = 0;
    int n = fscanf(f, "%d %d %d", &m, &v, &d);
    fclose(f);
    if (n != 3) return;
    g_out_saved.cmd_type = FMRB_AUDIO_CMD_SET_OUTPUT;
    g_out_saved.muted = m ? 1 : 0;
    g_out_saved.volume = (uint8_t)v;
    g_out_saved.level_db_x10 = (int16_t)d;
    audio_output_apply(&g_out_saved);
    ESP_LOGI(TAG, "output (saved): volume %d, %d dB/10%s", v, d, m ? ", muted" : "");
}

void audio_task_set_output(const fmrb_audio_output_cmd_t *out) {
    audio_output_apply(out);
    ESP_LOGI(TAG, "output: volume %u, %d dB/10%s", out->volume,
             out->level_db_x10, out->muted ? ", muted" : "");
    if (out->muted == g_out_saved.muted && out->volume == g_out_saved.volume &&
        out->level_db_x10 == g_out_saved.level_db_x10 && g_out_saved.cmd_type) {
        return;  /* Same as saved: the core resends it at every connection */
    }
    FILE *f = fopen(AUDIO_OUTPUT_PATH, "w");
    if (!f) {
        ESP_LOGW(TAG, "output settings not saved (%s)", AUDIO_OUTPUT_PATH);
        return;
    }
    fprintf(f, "%d %d %d\n", out->muted, out->volume, out->level_db_x10);
    fclose(f);
    g_out_saved = *out;
}

/* The MAIN instance's volume (the BGM under the effects), handed to
 * apuif_process_mix with every frame. 65536 = unity, as at boot. */
static volatile uint32_t g_main_gain_q16 = 65536;

void audio_task_set_main_volume(uint8_t percent) {
    if (percent > 100) percent = 100;
    g_main_gain_q16 = ((uint32_t)percent * 65536u) / 100u;
    ESP_LOGI(TAG, "main volume: %u%%", percent);
}

/* ---- End of an NSF song (fmruby-core doc/nsf_player_v2) ---------------
 *
 * The player decides when a song is over (nsf_player_end_frame: silence, a
 * loop heard NSF_END_LAPS times, or the time limit) and fades it out through
 * the MAIN volume; this task stops it once it is over and answers
 * FMRB_AUDIO_CMD_NSF_STATUS, which is how the app learns it should move on.
 * g_nsf_gen counts play commands so the app can tell its song from the last. */
static volatile uint16_t g_nsf_gen = 0;

/* The MAIN volume for this frame: the app's, times the song's fade. */
static uint32_t main_gain_now(void) {
    uint32_t g = g_main_gain_q16;
    nsf_player_t *p = g_nsf_player;
    if (p && p->playing) {
        g = (uint32_t)(((uint64_t)g * nsf_player_end_gain_q16(p)) >> 16);
    }
    return g;
}

/* After each frame's mix: feed the end detector, and stop the song once it
 * is over (the fade has reached silence, or it fell silent by itself). */
static void nsf_end_after_mix(void) {
    nsf_player_t *p = g_nsf_player;
    if (!p || !p->playing || apuif_main_is_held()) return;
    nsf_player_end_frame(p, apuif_main_level());
    if (!p->end.done) return;
    p->playing = 0;
    apuif_select(APUIF_INSTANCE_MAIN);
    apuif_write_reg(0x4015, 0x00);
    static const char *const names[] = { "?", "silence", "loop", "time limit" };
    ESP_LOGI(TAG, "NSF ended: %s after %lu frames (loop %lu frames)",
             names[p->end.reason & 3], (unsigned long)p->end.frames,
             (unsigned long)p->end.period);
}

void audio_task_nsf_status(fmrb_audio_nsf_status_t *st) {
    memset(st, 0, sizeof(*st));
    st->gen = g_nsf_gen;
    nsf_player_t *p = g_nsf_player;
    if (!p) return;
    const nsf_end_t *e = &p->end;
    if (e->done) {
        st->state = FMRB_AUDIO_NSF_ENDED;
    } else if (p->playing) {
        st->state = e->fade_left ? FMRB_AUDIO_NSF_FADING : FMRB_AUDIO_NSF_PLAYING;
    }
    st->reason = e->reason;
    st->track = (uint8_t)p->current_song;
    st->frames = e->frames;
    if (e->period) {
        st->period_frames = e->period > 0xFFFF ? 0xFFFF : (uint16_t)e->period;
        uint32_t laps = 1 + e->run / e->period;
        st->laps = laps > 255 ? 255 : (uint8_t)laps;
    }
}

/* The last stage before the output: every frame goes out through here. */
static void audio_out_write(int16_t *buf, int count) {
    if (count <= 0) return;
    if (g_out_silent) {
        memset(buf, 0, (size_t)count * sizeof(buf[0]));
    } else {
        uint32_t g = g_out_gain_q16;
        if (g < 65536) {
            for (int i = 0; i < count; i++) {
                buf[i] = (int16_t)(((int32_t)buf[i] * (int32_t)g) >> 16);
            }
        }
    }
    apuif_audio_write(buf, count, 1);
}

/* Add the playing clip to one frame the APU just produced. Called from every
 * place a frame is written out, so a clip keeps its shape whether the frame
 * came from the 60 Hz loop or from one of the immediate pushes. */
static void wav_mix_frame(int16_t *buf, int count) {
    if (count <= 0) return;
    /* Nothing playing is the normal state, and it costs nothing to say so:
     * the read is a plain load, and losing a race with a play_wav that has
     * not published yet only delays the clip by one 16 ms frame. */
    if (!g_wav_stream.playing) return;
    wav_lock();
    fmrb_wav_stream_mix(&g_wav_stream, buf, count);
    wav_unlock();
}

int audio_task_play_wav(const char *path) {
    if (!path || path[0] == '\0') {
        ESP_LOGW(TAG, "play_wav: empty path");
        return -1;
    }

    char full_path[256];
    const char *sep = path[0] == '/' ? "" : "/";
#ifdef CONFIG_IDF_TARGET_LINUX
    snprintf(full_path, sizeof(full_path), "flash%s%s", sep, path);
#else
    snprintf(full_path, sizeof(full_path), "/flash%s%s", sep, path);
#endif

    FILE *fp = fopen(full_path, "rb");
    if (!fp) {
        ESP_LOGW(TAG, "play_wav: cannot open %s", full_path);
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    /* Checked before reading: a file too big to play is also too big to hold. */
    if (fsize <= 0 || (uint32_t)fsize > FMRB_WAV_MAX_BYTES) {
        ESP_LOGW(TAG, "play_wav: %s is %ld bytes (limit %u)",
                 full_path, fsize, (unsigned)FMRB_WAV_MAX_BYTES);
        fclose(fp);
        return -1;
    }

    uint8_t *raw = (uint8_t *)apuemu_malloc((uint32_t)fsize);
    if (!raw) {
        ESP_LOGE(TAG, "play_wav: out of memory for %ld bytes", fsize);
        fclose(fp);
        return -1;
    }
    size_t rd = fread(raw, 1, (size_t)fsize, fp);
    fclose(fp);
    if (rd != (size_t)fsize) {
        ESP_LOGW(TAG, "play_wav: short read %zu/%ld on %s", rd, fsize, full_path);
        apuemu_free(raw);
        return -1;
    }

    fmrb_wav_info_t info;
    fmrb_wav_err_t err = fmrb_wav_parse(raw, (size_t)fsize, &info);
    if (err != FMRB_WAV_OK) {
        ESP_LOGW(TAG, "play_wav: %s rejected: %s", full_path, fmrb_wav_strerror(err));
        apuemu_free(raw);
        return -1;
    }

    wav_lock();
    wav_release_locked();
    g_wav_buf = raw;
    /* Rearranges the buffer in place: PCM moves to its front (aligned for
     * int16 reads), an ADPCM clip gets its decoder written over the header. */
    fmrb_wav_err_t serr = fmrb_wav_stream_start_file(&g_wav_stream, raw, &info,
                                                     FMRB_APU_MIX_RATE);
    if (serr != FMRB_WAV_OK) {
        wav_release_locked();
    }
    wav_unlock();

    if (serr != FMRB_WAV_OK) {
        ESP_LOGW(TAG, "play_wav: %s rejected: %s", full_path, fmrb_wav_strerror(serr));
        return -1;
    }
    ESP_LOGI(TAG, "play_wav: %s (%lu frames @ %lu Hz%s)", full_path,
             (unsigned long)info.frames, (unsigned long)info.sample_rate,
             info.format == FMRB_WAV_FORMAT_IMA_ADPCM ? ", IMA-ADPCM" : "");
    return 0;
}

int audio_task_stop_wav(void) {
    wav_lock();
    wav_release_locked();
    wav_unlock();
    return 0;
}

/* ------------------------------------------------------------------ */
/* Common functions (platform-independent APU operations)              */
/* ------------------------------------------------------------------ */

int audio_task_nsf_play(const char *path, int track) {
    if (!path || path[0] == '\0') {
        ESP_LOGW(TAG, "NSF play: empty path");
        return -1;
    }

#ifdef CONFIG_IDF_TARGET_LINUX
    /* Linux: paths are relative to project root */
    char full_path[256];
    snprintf(full_path, sizeof(full_path), "flash%s", path);
#else
    /* ESP32: paths are absolute via LittleFS */
    char full_path[256];
    snprintf(full_path, sizeof(full_path), "/flash%s", path);
#endif

    ESP_LOGI(TAG, "NSF play: %s", full_path);

    /* Stop current playback */
    if (g_nsf_player && g_nsf_player->playing) {
        g_nsf_player->playing = 0;
    }
    /* NSF takes MAIN, so whatever FMSQ was on MAIN has to give way -- the
     * mirror of play_slot(MAIN) stopping the NSF below. Two players writing
     * one instance is not a mix, it is one set of registers fought over. */
    if (g_fmsq_players[0] && g_fmsq_players[0]->playing) {
        g_fmsq_players[0]->playing = 0;
    }

    /* Free existing player if loaded from different file */
    if (g_nsf_player) {
        nsf_player_free(g_nsf_player);
    } else {
        g_nsf_player = (nsf_player_t *)apuemu_malloc(sizeof(nsf_player_t));
        if (!g_nsf_player) {
            ESP_LOGE(TAG, "NSF play: malloc failed");
            return -1;
        }
    }

    /* Load and start */
    if (nsf_player_load(g_nsf_player, full_path) != 0) {
        ESP_LOGE(TAG, "NSF play: failed to load %s", full_path);
        apuemu_free(g_nsf_player);
        g_nsf_player = NULL;
        return -1;
    }

    apuif_select(APUIF_INSTANCE_MAIN);
    nsf_player_start(g_nsf_player, track);
    apuif_main_hold(0);
    g_nsf_gen++;
    return 0;
}

/* "stop" means the caller wants the sound to end, whichever player is making
 * it. Stopping only the NSF used to be enough because an FMSQ could only be
 * on SUB and an effect killed it; now a BGM can hold MAIN, and one left
 * running outlives the app that started it -- the app's own stop, its Ctrl+Q
 * and the kernel's cleanup after a crash all arrive here, and all three did
 * nothing to it. Nothing at all once the boot-time NSF preload went away:
 * with no NSF ever played there is no player to stop and the silencing write
 * never ran either. */
void audio_task_stop_all(void) {
    ESP_LOGI(TAG, "audio stop");

    if (g_nsf_player) {
        g_nsf_player->playing = 0;
    }
    if (g_fmsq_players[0]) {
        g_fmsq_players[0]->playing = 0;
    }
    if (g_fmsq_players[1]) {
        g_fmsq_players[1]->playing = 0;
    }

    /* Silence the channels of both instances. Unconditional: the players
     * above hold notes in the APU, so clearing their flags alone leaves the
     * last one sounding. */
    apuif_select(APUIF_INSTANCE_MAIN);
    apuif_write_reg(0x4015, 0x00);
    apuif_select(APUIF_INSTANCE_SUB);
    apuif_write_reg(0x4015, 0x00);
    apuif_main_hold(0);
}

/* FmrbAudio#pause and #resume: the song on MAIN (NSF or FMSQ) stands still,
 * its player and its APU both, and goes on from there. Effects on SUB and a
 * WAV are not the song and keep sounding. "stop" and a new song on MAIN let
 * go of the hold, so it cannot outlive the app that asked for it. */
void audio_task_hold_main(bool held) {
    apuif_main_hold(held);
}

int audio_task_fmsq_play_slot(uint32_t music_id, uint8_t instance) {
    const uint8_t *data = NULL;
    uint32_t size = 0;

    if (instance > 1) {
        ESP_LOGE(TAG, "FMSQ play_slot: invalid instance %u", instance);
        return -1;
    }

    if (audio_handler_get_track(music_id, &data, &size) != 0) {
        ESP_LOGE(TAG, "FMSQ play_slot: track %lu not found", (unsigned long)music_id);
        return -1;
    }

    fmsq_player_t *player = g_fmsq_players[instance];
    if (!player) {
        player = (fmsq_player_t *)apuemu_malloc(sizeof(fmsq_player_t));
        if (!player) {
            ESP_LOGE(TAG, "FMSQ play_slot: malloc failed");
            return -1;
        }
        memset(player, 0, sizeof(fmsq_player_t));
        g_fmsq_players[instance] = player;
    }

    /* Stop current playback on this instance */
    player->playing = 0;

    int apu_inst = (instance == 0) ? APUIF_INSTANCE_MAIN : APUIF_INSTANCE_SUB;

    /* NSF lives on MAIN as well; stop it if we're about to overwrite MAIN.
     * SUB has no other shared user (note_on/off only writes when called),
     * so we don't need to stop anything when targeting SUB. */
    if (instance == 0 && g_nsf_player && g_nsf_player->playing) {
        g_nsf_player->playing = 0;
    }

    apuif_select(apu_inst);

#ifdef __linux__
    /* Flush ring buffers to minimize playback latency (Linux only) */
    apuif_ring_flush();
    audio_handler_flush();
#endif

    if (fmsq_player_load_from_memory(player, data, size) != 0) {
        ESP_LOGE(TAG, "FMSQ play_slot: load failed for track %lu", (unsigned long)music_id);
        return -1;
    }

    fmsq_player_reset(player);
    if (instance == 0) apuif_main_hold(0);
    ESP_LOGI(TAG, "FMSQ play_slot: track %lu on %s",
             (unsigned long)music_id, instance == 0 ? "MAIN" : "SUB");

#ifdef __linux__
    /* Immediately generate and push first frame to minimize latency */
    {
        int16_t buf[(NTSC_SAMPLE + 1) * 2];
        memset(buf, 0, sizeof(buf));
        int count = apuif_process_mix(buf, sizeof(buf) / sizeof(buf[0]), main_gain_now());
        wav_mix_frame(buf, count);
        audio_out_write(buf, count);
        audio_handler_push_samples();
    }
#endif

    return 0;
}

int audio_task_note_on(uint8_t channel, uint16_t freq, uint8_t volume, uint8_t duty, uint8_t sweep) {
    /* freq is a pitch in Hz for the tone channels, where 0 is meaningless,
     * but on noise it is a period index (0..15, plus the mode bit) where 0 is
     * the shortest period - a legal note. Rejecting 0 for every channel
     * silently dropped every noise hit at period 0. */
    if (freq == 0 && channel != FMRB_APU_CH_NOISE) return -1;

    /* note_on uses SUB; FMSQ/NSF stay on MAIN. Both APU instances are
     * mixed by apuif_process_mix, so BGM keeps playing during SE. */
    apuif_select(APUIF_INSTANCE_SUB);

#ifdef __linux__
    apuif_ring_flush();
    audio_handler_flush();  /* Also flush SHM ring buffer */
#endif

    switch (channel) {
    case FMRB_APU_CH_PULSE1:
    case FMRB_APU_CH_PULSE2:
        apu_pulse_note_on(channel, freq, volume, duty, sweep);
        break;
    case FMRB_APU_CH_TRIANGLE:
        apu_triangle_note_on(freq);
        break;
    case FMRB_APU_CH_NOISE:
        apu_noise_note_on(freq & 0x0F, (freq & 0x80) ? 1 : 0, volume);
        break;
    default:
        return -1;
    }

    ESP_LOGD(TAG, "note_on: ch=%d freq=%d vol=%d duty=%d", channel, freq, volume & 0x0F, duty);

#ifdef __linux__
    /* Generate one frame of samples and push immediately to SHM
     * to avoid waiting up to 16ms for the next 60Hz push cycle */
    {
        int16_t buf[(NTSC_SAMPLE + 1) * 2];
        memset(buf, 0, sizeof(buf));
        int count = apuif_process_mix(buf, sizeof(buf) / sizeof(buf[0]), main_gain_now());
        wav_mix_frame(buf, count);
        audio_out_write(buf, count);
        audio_handler_push_samples();
    }
#endif

    return 0;
}

int audio_task_note_off(uint8_t channel) {
    apuif_select(APUIF_INSTANCE_SUB);

    switch (channel) {
    case FMRB_APU_CH_PULSE1:
    case FMRB_APU_CH_PULSE2:
        apu_pulse_note_off(channel);
        break;
    case FMRB_APU_CH_TRIANGLE:
        apu_triangle_note_off();
        break;
    case FMRB_APU_CH_NOISE:
        apu_noise_note_off();
        break;
    default:
        return -1;
    }

    ESP_LOGD(TAG, "note_off: ch=%d", channel);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Platform-specific audio_task() main loop                           */
/* ------------------------------------------------------------------ */

#ifdef CONFIG_IDF_TARGET_LINUX

#define FMSQ_FILE_PATH "/project/flash/data/test.fmsq"

void audio_task(void *pvParameters) {
    wav_init();
    audio_output_load();
    ESP_LOGI(TAG, "Audio task started (Linux)");

    /* Initialize SDL2 audio handler */
    if (audio_handler_init() < 0) {
        ESP_LOGE(TAG, "Audio handler initialization failed");
        return;
    }

    /* Initialize main APU (instance 0: NSF) */
    apuif_init();

    /* No NSF is loaded here: a play command always names the file it wants,
     * and the play path allocates the player itself. */

    /* Initialize sub APU (instance 1: note_on/off SE and optional SE-FMSQ) */
    apuif_init_sub();

    /* Preload the default test FMSQ into the MAIN slot. SUB slot stays
     * NULL until an app calls play_slot with instance=1. */
    g_fmsq_players[0] = (fmsq_player_t *)apuemu_malloc(sizeof(fmsq_player_t));
    if (g_fmsq_players[0]) {
        if (fmsq_player_load(g_fmsq_players[0], FMSQ_FILE_PATH) == 0) {
            fmsq_player_reset(g_fmsq_players[0]);
            g_fmsq_players[0]->playing = 0;  /* Wait for play command */
            ESP_LOGI(TAG, "FMSQ loaded: %d frames (waiting for play command)", g_fmsq_players[0]->frame_count);
        } else {
            ESP_LOGW(TAG, "No FMSQ file at %s", FMSQ_FILE_PATH);
            apuemu_free(g_fmsq_players[0]);
            g_fmsq_players[0] = NULL;
        }
    }

    /* 60Hz audio processing loop */
    const uint32_t frame_interval_ms = 16;

    while (task_running) {
        /* Tick NSF player on main APU instance */
        const bool main_held = apuif_main_is_held();
        if (!main_held && g_nsf_player && g_nsf_player->playing) {
            apuif_select(APUIF_INSTANCE_MAIN);
            nsf_player_tick(g_nsf_player);
        }

        /* Tick FMSQ players on whichever APU instances they were started
         * on. instance 0 = MAIN (with NSF), instance 1 = SUB (with SE). */
        for (int i = 0; i < 2; i++) {
            if (i == 0 && main_held) continue;
            if (g_fmsq_players[i] && g_fmsq_players[i]->playing) {
                apuif_select(i == 0 ? APUIF_INSTANCE_MAIN : APUIF_INSTANCE_SUB);
                fmsq_player_tick(g_fmsq_players[i]);
            }
        }

        /* Process both APU instances and mix output */
        int16_t buffer[(NTSC_SAMPLE + 1) * 2];
        memset(buffer, 0, sizeof(buffer));
        int count = apuif_process_mix(buffer, sizeof(buffer) / sizeof(buffer[0]), main_gain_now());
        nsf_end_after_mix();
        wav_mix_frame(buffer, count);
        audio_out_write(buffer, count);

#ifdef CONFIG_IDF_TARGET_LINUX
        /* Transfer APU ring buffer samples to SHM for SDL2 process */
        audio_handler_push_samples();
        audio_latency_flush();
#endif

        vTaskDelay(pdMS_TO_TICKS(frame_interval_ms));
    }

    for (int i = 0; i < 2; i++) {
        if (g_fmsq_players[i]) {
            fmsq_player_free(g_fmsq_players[i]);
            apuemu_free(g_fmsq_players[i]);
            g_fmsq_players[i] = NULL;
        }
    }
    if (g_nsf_player) {
        nsf_player_free(g_nsf_player);
        apuemu_free(g_nsf_player);
        g_nsf_player = NULL;
    }
    audio_handler_cleanup();

    ESP_LOGI(TAG, "Audio task stopped");
    vTaskDelete(NULL);
}

#else /* ESP32 */

#include "esp_timer.h"

void audio_task(void *pvParameters) {
    wav_init();
    audio_output_load();
    ESP_LOGI(TAG, "Audio task started on core %d", xPortGetCoreID());

    /* Initialize main APU (instance 0: NSF) */
    apuif_init();

    /* Initialize sub APU (instance 1: FMSQ + note_on/off) */
    apuif_init_sub();

    /* No NSF is loaded here: a play command always names the file it wants,
     * and the play path allocates the player itself. */

    /* 60Hz timing */
    const uint64_t target_frame_time_us = 16667;
    uint64_t next_frame_time = esp_timer_get_time();

    while (task_running) {
        /* Tick NSF player on main APU instance */
        const bool main_held = apuif_main_is_held();
        if (!main_held && g_nsf_player && g_nsf_player->playing) {
            apuif_select(APUIF_INSTANCE_MAIN);
            nsf_player_tick(g_nsf_player);
        }

        /* Tick FMSQ players on whichever APU instances they were started
         * on. instance 0 = MAIN (with NSF), instance 1 = SUB (with SE). */
        for (int i = 0; i < 2; i++) {
            if (i == 0 && main_held) continue;
            if (g_fmsq_players[i] && g_fmsq_players[i]->playing) {
                apuif_select(i == 0 ? APUIF_INSTANCE_MAIN : APUIF_INSTANCE_SUB);
                fmsq_player_tick(g_fmsq_players[i]);
            }
        }

        /* Process both APU instances and mix output */
        int16_t buffer[(NTSC_SAMPLE + 1) * 2];
        memset(buffer, 0, sizeof(buffer));
        int count = apuif_process_mix(buffer, sizeof(buffer) / sizeof(buffer[0]), main_gain_now());
        nsf_end_after_mix();
        wav_mix_frame(buffer, count);
        audio_out_write(buffer, count);

        audio_latency_flush();

        /* Frame timing */
        next_frame_time += target_frame_time_us;
        uint64_t now = esp_timer_get_time();
        int64_t sleep_time_us = next_frame_time - now;

        if (sleep_time_us > 1000) {
            vTaskDelay(pdMS_TO_TICKS(sleep_time_us / 1000));
        } else if (sleep_time_us < 0) {
            next_frame_time = now;
        }
    }

    for (int i = 0; i < 2; i++) {
        if (g_fmsq_players[i]) {
            fmsq_player_free(g_fmsq_players[i]);
            apuemu_free(g_fmsq_players[i]);
            g_fmsq_players[i] = NULL;
        }
    }
    if (g_nsf_player) {
        nsf_player_free(g_nsf_player);
        apuemu_free(g_nsf_player);
        g_nsf_player = NULL;
    }

    ESP_LOGI(TAG, "Audio task stopped");
    vTaskDelete(NULL);
}

#endif /* CONFIG_IDF_TARGET_LINUX */
