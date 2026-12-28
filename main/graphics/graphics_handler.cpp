#include <cstdio>
#include <cstring>
#include <cinttypes>
#include <map>

#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include "lgfx/Fonts/misaki/lgfx_misaki_fonts.hpp"
// A PNG into a sprite image with the system's transparency rule; from the
// fmruby-core checkout next to this one (main/CMakeLists.txt), not copied.
#include "fmrb_png332_pngle.h"
#include "fmrb_png_data.hpp"
#include "partial_present.h"

extern "C" {
#include "graphics_handler.h"
#include "fmrb_link_protocol.h"
#include "fmrb_tile_copy.h"
#include "fmrb_gfx.h"
#include "fmrb_bmp332.h"
#include "esp_log.h"
#include "display_interface.h"
#include "../mempool/fmrb_mempool.h"
#include "../mempool/fmrb_sprite_pool.h"
#include "sprite_manager.h"
#include "../tasks/graphics_task.h"
#include "gfx_vm.h"
#if FMRB_PARTIAL_PRESENT == 2
#include "fmrb_time.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
#include <sys/stat.h>       // mkdir, for EXPORT_FRAME
#include <stdlib.h>
#include "socket_server.h"  // For socket_server_send_ack
#include "display_shm.h"    // screen size changes (SET_SCREEN_MODE)
#else
#include "comm_interface.h"
#include "esp_heap_caps.h"
#endif
}

static const char *TAG = "graphics_handler";

// Largest sprite sheet file LOAD_SPRITE_IMAGE_BMP reads (an 8-bit BMP or a
// PNG; the name is older than the PNG). The Linux simulator takes the sheets
// the Modern machines load (fmrb_bmp332.c has the matching side limit); the
// ESP32 keeps its 64 KB, which only a BMP comes near.
#if defined(CONFIG_IDF_TARGET_LINUX)
#define GH_SPRITE_BMP_MAX_FILE (256 * 1024)
#else
#define GH_SPRITE_BMP_MAX_FILE 65536
#endif

// The sprite image a PNG is decoded into (RGB332, one byte a pixel, rows of
// stride bytes). fmrb_png332_pngle_decode stops at the image's size.
typedef struct {
    uint8_t *buf;
    int32_t stride;
} sprite_png_dst_t;

static void sprite_png_put(void *ud, uint32_t x, uint32_t y, uint8_t rgb332)
{
    sprite_png_dst_t *d = (sprite_png_dst_t *)ud;
    d->buf[(size_t)y * (size_t)d->stride + x] = rgb332;
}

// DRAW_TILE_SCALED (fmrb_link_protocol.h): each source pixel as a k x k block
// (scale k >= 1), or every d-th pixel of every d-th row (scale -d). A row's
// run of one colour is one fillRect, transparent runs are skipped, and every
// rect is cut to the canvas and to the command's clip rect here, so the
// canvas's own clip state is never touched.
static void draw_tile_scaled(LGFX_Sprite *src, LGFX_Sprite *dst,
                             const fmrb_link_graphics_draw_tile_scaled_t *cmd,
                             bool has_transparent, uint8_t transparent_color)
{
    int k = cmd->scale;
    if (k > FMRB_LINK_TILE_SCALE_MAX) k = FMRB_LINK_TILE_SCALE_MAX;
    if (k < -FMRB_LINK_TILE_SCALE_MAX) k = -FMRB_LINK_TILE_SCALE_MAX;
    const int step = k < -1 ? -k : 1;   // source pixels per destination pixel
    const int cell = k > 1 ? k : 1;     // destination pixels per source pixel

    int cx0 = 0, cy0 = 0, cx1 = dst->width(), cy1 = dst->height();
    if (cmd->clip_w > 0 && cmd->clip_h > 0) {
        if (cmd->clip_x > cx0) cx0 = cmd->clip_x;
        if (cmd->clip_y > cy0) cy0 = cmd->clip_y;
        if (cmd->clip_x + (int)cmd->clip_w < cx1) cx1 = cmd->clip_x + (int)cmd->clip_w;
        if (cmd->clip_y + (int)cmd->clip_h < cy1) cy1 = cmd->clip_y + (int)cmd->clip_h;
    }
    if (cx0 >= cx1 || cy0 >= cy1) return;

    const int sw = src->width();
    const int sh = src->height();
    const int out_w = ((int)cmd->w + step - 1) / step;
    const int out_h = ((int)cmd->h + step - 1) / step;
    for (int j = 0; j < out_h; j++) {
        const int sy = cmd->src_y + j * step;
        if (sy < 0 || sy >= sh) continue;
        int y0 = cmd->dst_y + j * cell;
        int y1 = y0 + cell;
        if (y1 <= cy0) continue;
        if (y0 >= cy1) break;
        if (y0 < cy0) y0 = cy0;
        if (y1 > cy1) y1 = cy1;
        int i = 0;
        while (i < out_w) {
            const int sx = cmd->src_x + i * step;
            if (sx < 0 || sx >= sw) { i++; continue; }
            const uint8_t c = (uint8_t)src->readPixelValue(sx, sy);
            int n = 1;
            while (i + n < out_w) {
                const int nx = cmd->src_x + (i + n) * step;
                if (nx < 0 || nx >= sw || (uint8_t)src->readPixelValue(nx, sy) != c) break;
                n++;
            }
            if (!(has_transparent && c == transparent_color)) {
                int x0 = cmd->dst_x + i * cell;
                int x1 = x0 + n * cell;
                if (x0 < cx0) x0 = cx0;
                if (x1 > cx1) x1 = cx1;
                if (x0 < x1) dst->fillRect(x0, y0, x1 - x0, y1 - y0, c);
            }
            i += n;
        }
    }
}

// Only what changed is composited and pushed (partial_present.h; fmruby-core
// doc/reference/partial_present.md), until FMRB_LINK_GFX_SET_PARTIAL_PRESENT
// asks for whole frames. The state is in PSRAM (pp_state).
//
// PP_DRAWS_ON names the canvas the current command draws on. The background is
// shown as it is drawn, without a present, so its draw buffer has to be looked
// at whenever a command may have touched it; the note is taken after the
// command (graphics_handler_process_command), so a frame in the middle of one
// is followed by another. A command that draws straight into a draw buffer
// has to say so here.
#define PP_SCREEN 0xFFFF
#define PP_DRAWS_ON(id) (pp_state->drawing = (id))

// Boot screen hand-off. Set when the core presents its first frame; until then
// the render loop leaves the framebuffer alone so graphics_task's boot text
// stays on screen. See graphics_handler_render_frame_internal.
static bool s_first_present_seen = false;
static bool s_boot_screen_cleared = false;

extern "C" uint32_t graphics_handler_get_and_reset_present_count(void) {
    if (!pp_state) return 0;
    uint32_t count = pp_state->present_count;
    pp_state->present_count = 0;
    return count;
}

// Mutex to protect canvas state (render_buffer, push_x/y, is_visible, etc.)
// between graphics_task (render) and message_handler_task (command processing)
static SemaphoreHandle_t g_canvas_mutex = nullptr;

// Get g_lgfx from display interface (defined in display_sdl2.cpp or display_cvbs.cpp)
static LovyanGFX* g_lgfx = nullptr;

// Next canvas ID to allocate
static uint16_t g_next_canvas_id = 1;

// Ids count up in a uint16_t and go round after 65,535 creations. Take the
// next one that is not 0 (the screen / the error value) and not held by a
// live entry, so a long-running app never gets an id that still names
// another one. The tables are far smaller than the id space, so a free id
// comes within a few steps; 0 only if every id were taken.
template <typename Taken>
static uint16_t take_free_id(uint16_t *next, Taken taken) {
    for (uint32_t tries = 0; tries < 0x10000u; tries++) {
        uint16_t id = (*next)++;
        if (id != 0 && !taken(id)) return id;
    }
    return 0;
}

// Canvas state structure
typedef struct {
    uint16_t canvas_id;
    // SET_SPRITE_IMAGE_TARGET: while non-zero, this canvas's drawing goes to
    // that sprite image. Per canvas, so an app drawing into its picture never
    // takes another app's drawing with it. Next to canvas_id, where the
    // pointers below leave two bytes of padding anyway.
    sprite_image_id_t image_target;
    LGFX_Sprite* draw_buffer;      // Drawing buffer (front buffer for user drawing)
    LGFX_Sprite* render_buffer;    // Rendering buffer (back buffer for composition)
    void* draw_buffer_mem;         // External memory for draw_buffer
    void* render_buffer_mem;       // External memory for render_buffer
    int16_t z_order;               // Z-order (0=bottom, higher=front, SystemApp=0 fixed)
    int16_t push_x, push_y;        // Position to push to screen
    bool is_visible;               // Visibility flag
    uint16_t width, height;        // Canvas allocated dimensions (always max screen size)
    uint16_t active_width, active_height;  // Active drawing area (can be resized)
    bool dirty;                    // Redraw flag
    bool use_transparent;          // Use transparent color key during composition
    uint8_t transparent_color;     // RGB332 color treated as transparent

    // Sub-rect compositing regions. When region_count > 0 the compositor copies
    // only these regions (each with its own transparent/opaque mode) instead of
    // pushing the whole active area. region_count = 0 restores the default
    // full-area pushSprite path. Updated by SET_COMPOSITE_REGIONS RPC.
    uint8_t region_count;
    fmrb_link_graphics_composite_region_t regions[FMRB_LINK_MAX_COMPOSITE_REGIONS];

    // Sprite compositing clip. Sprites land on the render buffer after the
    // drawn content, so without a clip they cover the window frame the app
    // drew into the same canvas. clip_w = 0 means no clip (canvas bounds
    // only, the default). Held here rather than on the sprite itself because
    // LGFX_Sprite::setBuffer() resets the clip rect on every resize.
    // Updated by SET_SPRITE_CLIP RPC.
    uint16_t clip_x, clip_y;
    uint16_t clip_w, clip_h;
#if defined(CONFIG_IDF_TARGET_LINUX)
    // The render buffer holds a frame laid out for the current active size
    // (a present since the last resize). The screen mode switch waits for
    // one from the owner canvas.
    bool committed_fresh;
#endif
} canvas_state_t;

// Maximum number of canvases
#define MAX_CANVAS_COUNT 16

// Canvas management
static canvas_state_t g_canvases[MAX_CANVAS_COUNT];
static size_t g_canvas_count = 0;

// Cursor management
static LGFX_Sprite* g_cursor_sprite = nullptr;
static LGFX_Sprite* g_cursor_save = nullptr;   // Saved pixels under cursor
// Default false: cursor stays hidden until Core sends CURSOR_SET_VISIBLE(true)
// (system_desktop triggers it after the boot animation finishes).
static bool g_cursor_visible = false;
static bool g_cursor_drawn = false;             // Whether cursor is currently baked into screen_buffer
static int g_cursor_x = 240;  // Default: screen center
static int g_cursor_y = 135;
static int g_cursor_save_x = 0;  // Position where pixels were saved
static int g_cursor_save_y = 0;
static const uint32_t CURSOR_TRANSPARENT_COLOR = 0xFF00FF;  // Magenta

// 16x16 arrow cursor pattern (0=transparent, 1=white outline, 2=black body)
// Classic Windows-style pointer arrow with clean lines
static const uint8_t cursor_pattern[16][16] = {
    {1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 2, 2, 2, 1, 0, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 0, 0, 0, 0, 0},
    {1, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0},
    {1, 2, 2, 1, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 2, 1, 0, 1, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 1, 0, 0, 1, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 1, 2, 2, 1, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0},
};

// Screen double buffer for compositing all canvases
static uint16_t g_current_target = FMRB_CANVAS_SCREEN;  // 0=screen, other=canvas
// The image target of drawing on the screen itself (canvas 0), which has no
// canvas_state_t; every canvas keeps its own (canvas_state_t::image_target).
static sprite_image_id_t g_screen_image_target = 0;
static volatile bool g_graphics_initialized = false;  // Flag to prevent multiple initializations (volatile for cross-task access)

// Image store for CREATE_IMAGE_FROM_FILE / DRAW_IMAGE / DELETE_IMAGE
#define MAX_IMAGE_STORE 8

typedef struct {
    uint16_t image_id;
    LGFX_Sprite* sprite;    // Decoded sprite (NULL if raw PNG mode)
    uint8_t *png_data;      // Raw PNG data (for direct drawPng)
    uint32_t png_data_len;  // Raw PNG data length
    uint16_t width;
    uint16_t height;
    bool in_use;
} image_store_entry_t;

static image_store_entry_t g_image_store[MAX_IMAGE_STORE];
static uint16_t g_next_image_id = 1;

// Mask store for CREATE_MASK / DELETE_MASK / DRAW_IMAGE_MASKED.
// Each entry holds a 1bpp bitmap allocated in PSRAM (heap on linux).
#define MAX_MASK_STORE 16

typedef struct {
    bool in_use;
    uint16_t mask_id;
    uint16_t canvas_id;  // 0 = unbound; freed on DELETE_CANVAS otherwise
    uint16_t width, height;
    uint8_t *data;       // ceil(width/8) * height bytes, MSB-first per byte
} mask_store_entry_t;

static mask_store_entry_t g_mask_store[MAX_MASK_STORE];
static uint16_t g_next_mask_id = 1;

static mask_store_entry_t* mask_store_find(uint16_t mask_id) {
    if (mask_id == 0) return nullptr;
    for (int i = 0; i < MAX_MASK_STORE; i++) {
        if (g_mask_store[i].in_use && g_mask_store[i].mask_id == mask_id) {
            return &g_mask_store[i];
        }
    }
    return nullptr;
}

static void mask_store_free_entry(mask_store_entry_t *entry) {
    if (!entry) return;
    if (entry->data) {
        free(entry->data);
        entry->data = nullptr;
    }
    entry->in_use = false;
    entry->mask_id = 0;
    entry->canvas_id = 0;
    entry->width = entry->height = 0;
}

// Free all masks bound to the given canvas. Called when the canvas is
// deleted so the mask pool doesn't leak across app sessions.
static int mask_store_free_for_canvas(uint16_t canvas_id) {
    int freed = 0;
    for (int i = 0; i < MAX_MASK_STORE; i++) {
        if (g_mask_store[i].in_use && g_mask_store[i].canvas_id == canvas_id) {
            mask_store_free_entry(&g_mask_store[i]);
            freed++;
        }
    }
    return freed;
}

// Transparent color key for image sprites (RGB332)
// Used as background fill before drawPng; transparent pixels remain this color.
// pushSprite skips pixels matching this color.
// 0xFE = R:7 G:7 B:2 -- near-white, unlikely to appear in actual image content.
#define IMAGE_TRANSPARENT_COLOR 0xFE

// Canvas helper functions
static canvas_state_t* canvas_state_find(uint16_t canvas_id) {
    for (size_t i = 0; i < g_canvas_count; i++) {
        if (g_canvases[i].canvas_id == canvas_id) {
            return &g_canvases[i];
        }
    }
    return nullptr;
}

static canvas_state_t* canvas_state_alloc(uint16_t canvas_id, uint16_t req_width, uint16_t req_height,
                                          int16_t z_order, bool use_transparent, uint8_t transparent_color) {
    if (g_canvas_count >= MAX_CANVAS_COUNT) {
        ESP_LOGE(TAG, "Maximum canvas count reached (%d)", MAX_CANVAS_COUNT);
        return nullptr;
    }

    canvas_state_t* canvas = &g_canvases[g_canvas_count];
    // Note: g_canvas_count is incremented AFTER all initialization is complete
    // to prevent race condition with graphics_task render loop
    canvas->canvas_id = canvas_id;

    // Always allocate at display screen size to avoid reallocation on resize
#if defined(CONFIG_IDF_TARGET_LINUX)
    // The pool buffers also hold a 640x360 canvas (fmrb_mempool.c), and the
    // screen itself changes size in the screen mode, so the
    // allocation is the pool's and not g_lgfx's. A request larger than that
    // would draw past the buffer: it is cut down to what fits.
    fmrb_mempool_canvas_max_size(&canvas->width, &canvas->height);
    if (req_width > canvas->width || req_height > canvas->height) {
        ESP_LOGW(TAG, "Canvas %u: %ux%u is larger than a canvas buffer (%ux%u), cut down",
                 canvas_id, req_width, req_height, canvas->width, canvas->height);
        if (req_width > canvas->width) req_width = canvas->width;
        if (req_height > canvas->height) req_height = canvas->height;
    }
    canvas->committed_fresh = false;
#else
    canvas->width = g_lgfx->width();
    canvas->height = g_lgfx->height();
#endif

    // Set initial active size to requested size
    canvas->active_width = req_width;
    canvas->active_height = req_height;

    // Assign final z_order up front so render task never observes a stale
    // placeholder value during the publish window.
    canvas->z_order = z_order;
    canvas->push_x = 0;
    canvas->push_y = 0;
    canvas->is_visible = false;  // Initially invisible until first present()
    canvas->dirty = false;
    canvas->use_transparent = use_transparent;
    canvas->transparent_color = transparent_color;
    canvas->region_count = 0;
    canvas->clip_x = 0;
    canvas->clip_y = 0;
    canvas->clip_w = 0;   // 0 = no sprite clip (canvas bounds)
    canvas->clip_h = 0;
    canvas->image_target = 0;

    // Allocate external memory for draw buffer from mempool
    canvas->draw_buffer_mem = fmrb_mempool_canvas_alloc_buffer();
    if (!canvas->draw_buffer_mem) {
        ESP_LOGE(TAG, "Failed to allocate draw buffer memory for canvas %u", canvas_id);
        return nullptr;
    }

    // Allocate external memory for render buffer from mempool
    canvas->render_buffer_mem = fmrb_mempool_canvas_alloc_buffer();
    if (!canvas->render_buffer_mem) {
        ESP_LOGE(TAG, "Failed to allocate render buffer memory for canvas %u", canvas_id);
        fmrb_mempool_canvas_free_buffer(canvas->draw_buffer_mem);
        canvas->draw_buffer_mem = nullptr;
        return nullptr;
    }

    // Create draw buffer sprite and set external buffer
    canvas->draw_buffer = new LGFX_Sprite(g_lgfx);
    canvas->draw_buffer->setColorDepth(8);  // RGB332
    canvas->draw_buffer->setBuffer(canvas->draw_buffer_mem, req_width, req_height, 8);

    // Create render buffer sprite and set external buffer
    canvas->render_buffer = new LGFX_Sprite(g_lgfx);
    canvas->render_buffer->setColorDepth(8);  // RGB332
    canvas->render_buffer->setBuffer(canvas->render_buffer_mem, req_width, req_height, 8);

    if (use_transparent) {
        // Pre-fill both buffers with the transparent color so uninitialized
        // pixels composite as transparent instead of leaking buffer contents.
        canvas->draw_buffer->fillScreen(transparent_color);
        canvas->render_buffer->fillScreen(transparent_color);
        ESP_LOGI(TAG, "Canvas ID=%u: transparency enabled (color=0x%02X)",
                 canvas_id, transparent_color);
    }

    // Publish the new canvas atomically with respect to the render task.
    // Without the mutex, render could observe g_canvas_count++ before the
    // structure fields are flushed, or sort/composite while we are still
    // writing.
    xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
    g_canvas_count++;
    xSemaphoreGive(g_canvas_mutex);

    ESP_LOGI(TAG, "Canvas allocated: ID=%u, allocated_size=%dx%d, active_size=%dx%d, z_order=%d",
              canvas_id, canvas->width, canvas->height,
              canvas->active_width, canvas->active_height, canvas->z_order);
    return canvas;
}

static void canvas_state_free(canvas_state_t* canvas) {
    if (!canvas) return;

    ESP_LOGI(TAG, "Freeing canvas ID=%u", canvas->canvas_id);

    // Hold the mutex across buffer destruction and array compaction.
    // The render task dereferences render_buffer/draw_buffer and walks the
    // canvas array under the same mutex, so freeing or shifting without it
    // can be observed mid-render.
    xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);

    if (canvas->draw_buffer) {
        delete canvas->draw_buffer;
        canvas->draw_buffer = nullptr;
    }
    if (canvas->render_buffer) {
        delete canvas->render_buffer;
        canvas->render_buffer = nullptr;
    }

    // Free external memory buffers back to mempool
    if (canvas->draw_buffer_mem) {
        fmrb_mempool_canvas_free_buffer(canvas->draw_buffer_mem);
        canvas->draw_buffer_mem = nullptr;
    }
    if (canvas->render_buffer_mem) {
        fmrb_mempool_canvas_free_buffer(canvas->render_buffer_mem);
        canvas->render_buffer_mem = nullptr;
    }

    // Remove from array by shifting remaining elements
    size_t index = canvas - g_canvases;
    if (index < g_canvas_count - 1) {
        memmove(&g_canvases[index], &g_canvases[index + 1],
                (g_canvas_count - index - 1) * sizeof(canvas_state_t));
    }
    g_canvas_count--;

    xSemaphoreGive(g_canvas_mutex);
}

// Compare function for qsort (sort by z_order ascending)
static int canvas_compare_zorder(const void* a, const void* b) {
    const canvas_state_t* ca = (const canvas_state_t*)a;
    const canvas_state_t* cb = (const canvas_state_t*)b;
    return ca->z_order - cb->z_order;
}

static void canvas_sort_by_zorder() {
    if (g_canvas_count > 1) {
        qsort(g_canvases, g_canvas_count, sizeof(canvas_state_t), canvas_compare_zorder);
    }
}

#if defined(CONFIG_IDF_TARGET_LINUX)
// ============================================================
// Screen mode: another screen for one fullscreen app (Linux build only)
//
// The Modern simulator's counterpart of display_local's screen mode in
// fmruby-core (main/drivers/display_local/display_local_task.cpp). The rules
// are the ones described with SET_SCREEN_MODE in fmruby-core's
// fmrb_link_protocol.h; when one side changes, change the other.
//
// Normally every visible canvas is composited into the base screen (426x240
// or 640x360 on the Modern simulator). SET_SCREEN_MODE asks for the other of
// Modern's two screens instead (the "alternate" one): one canvas, the owner
// (a fullscreen app's), is shown alone on a screen of that size -- 640x360 on
// a 426x240 base, for an app laid out for 640x360 (doc/fullscreen_hires);
// 426x240 on a 640x360 base, for an app laid out for 426x240
// (doc/modern_resolution R1b). The switch waits: a request makes it PENDING
// and the previous picture is held until the owner presents a frame at the
// new size (either direction), at most SCREEN_MODE_WAIT_MS. While on the
// alternate screen, the screen goes back by itself when the owner canvas is
// deleted or hidden, or has had no frame at that size for
// SCREEN_MODE_WAIT_MS.
//
// The state is read and written with g_canvas_mutex held: by the command
// handler (the requests, the presents, the resizes) and by the render task
// (the time-outs, and the screen size itself, which only the render task
// changes, between two frames).
// ============================================================

#define SCREEN_MODE_HIRES_W  FMRB_CANVAS_HIRES_WIDTH
#define SCREEN_MODE_HIRES_H  FMRB_CANVAS_HIRES_HEIGHT
#define SCREEN_MODE_STD_W    426
#define SCREEN_MODE_STD_H    240
// Canvases at or above this z are the system's own (the core's
// FMRB_GFX_Z_SYSTEM_OVERLAY), shown over the full-screen picture too.
#define SCREEN_MODE_SYSTEM_OVERLAY_Z 30000
#define SCREEN_MODE_WAIT_MS  500

typedef struct {
    bool     alt;                // the alternate screen is current
    bool     pending;            // a switch was asked for and is waiting
    bool     pending_alt;        // ... towards this mode
    bool     force_render;       // the wait timed out: render once regardless
    uint16_t alt_w, alt_h;       // the alternate screen's size (0 before a request)
    uint16_t owner;              // canvas the switch/mode belongs to
    uint32_t pending_since_ms;
    uint32_t switches;           // completed switches, for the log
    // The owner was resized (UPDATE_WINDOW) and has not yet shown that it
    // handled the resize; its presents until then are laid out for the old
    // size. The acknowledgement is the SET_SPRITE_CLIP FmrbApp sends from its
    // resize handler.
    bool     owner_resize_unacked;
    // On the alternate screen, since when the owner has had nothing that can
    // be shown; 0 while it has.
    uint32_t owner_unshowable_since_ms;
    // The owner the screen was taken back from because it had nothing to
    // show in time (screen_mode_poll), not because it left or was asked to.
    // An app that is slow to draw its first frame -- the mahjong table loads
    // its tile sheets over the link first, seconds in the simulator -- gets
    // the screen back when that frame does arrive at the alternate size.
    // Cleared by any request and when that canvas is hidden or deleted.
    uint16_t late_owner;
} screen_mode_state_t;

static screen_mode_state_t s_smode;

static uint32_t screen_mode_now_ms(void) {
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static void screen_mode_base_size(int *w, int *h) {
    uint16_t bw = 0, bh = 0;
    shm_display_get_base_size(&bw, &bh);
    *w = bw;
    *h = bh;
}

// Whether w x h is the alternate screen for this base: 640x360 from a base
// smaller than that, 426x240 from the 640x360 base.
static bool screen_mode_alt_ok(int w, int h) {
    int bw, bh;
    screen_mode_base_size(&bw, &bh);
    if (w == SCREEN_MODE_HIRES_W && h == SCREEN_MODE_HIRES_H) {
        return bw < SCREEN_MODE_HIRES_W && bh < SCREEN_MODE_HIRES_H;
    }
    if (w == SCREEN_MODE_STD_W && h == SCREEN_MODE_STD_H) {
        return bw == SCREEN_MODE_HIRES_W && bh == SCREEN_MODE_HIRES_H;
    }
    return false;
}

static bool screen_mode_at_alt(const canvas_state_t *c) {
    return s_smode.alt_w != 0 &&
           c->active_width == s_smode.alt_w && c->active_height == s_smode.alt_h;
}

// A canvas seen on the base screen that is a fullscreen app's about to get
// (or just leaving) the alternate screen. Laid out for that screen, it would
// show as its top-left corner; it is left out until the switch completes.
// - On a base smaller than 640x360: a canvas at 640x360.
// - On the 640x360 base: an opaque canvas at 426x240 placed at the origin,
//   as a fullscreen app's is. A window can be 426x240 too; the core's
//   display_local asks the app context whether the canvas is a fullscreen
//   app's, which is not known here, so this goes by the shape: a window with
//   rounded (colour-keyed) corners is never left out, but an opaque 426x240
//   window placed exactly at the origin would be.
static bool screen_mode_hide_on_base(const canvas_state_t *c) {
    if (s_smode.alt) return false;
    int bw, bh;
    screen_mode_base_size(&bw, &bh);
    if (bw == SCREEN_MODE_HIRES_W && bh == SCREEN_MODE_HIRES_H) {
        return c->active_width == SCREEN_MODE_STD_W && c->active_height == SCREEN_MODE_STD_H &&
               c->push_x == 0 && c->push_y == 0 && !c->use_transparent &&
               c->region_count == 0;
    }
    return c->active_width == SCREEN_MODE_HIRES_W && c->active_height == SCREEN_MODE_HIRES_H;
}

// On the alternate screen: the owner has a frame at that size, on a visible
// canvas.
static bool screen_mode_owner_showable(void) {
    canvas_state_t *c = canvas_state_find(s_smode.owner);
    return c && c->is_visible && c->committed_fresh && c->render_buffer &&
           screen_mode_at_alt(c);
}

// The switch itself. The screen sprite is resized by the render task
// (screen_mode_fit_screen), so this only changes the mode.
static void screen_mode_apply(bool alt, const char *why) {
    uint32_t waited = s_smode.pending ? screen_mode_now_ms() - s_smode.pending_since_ms : 0;
    s_smode.pending = false;
    s_smode.alt = alt;
    if (!alt) {
        s_smode.owner = 0;
        s_smode.owner_resize_unacked = false;
    }
    s_smode.switches++;
    s_smode.owner_unshowable_since_ms = 0;
    if (alt) {
        ESP_LOGI(TAG, "screen mode: %ux%u owner=%u (%s, waited %lums, switch #%lu)",
                 s_smode.alt_w, s_smode.alt_h, s_smode.owner, why,
                 (unsigned long)waited, (unsigned long)s_smode.switches);
    } else {
        ESP_LOGI(TAG, "screen mode: base owner=%u (%s, waited %lums, switch #%lu)",
                 s_smode.owner, why, (unsigned long)waited, (unsigned long)s_smode.switches);
    }
}

// The owner the screen was taken back from presented its frame at the
// alternate size after all (late_owner): it gets the screen now.
static void screen_mode_late_present(uint16_t canvas_id) {
    if (canvas_id == 0 || canvas_id != s_smode.late_owner) return;
    if (s_smode.alt || s_smode.pending) return;
    canvas_state_t *c = canvas_state_find(canvas_id);
    if (!c || !c->is_visible || !c->committed_fresh || !screen_mode_at_alt(c)) return;
    s_smode.late_owner = 0;
    s_smode.owner = canvas_id;
    s_smode.owner_resize_unacked = false;
    screen_mode_apply(true, "owner presented late");
}

static void screen_mode_try_complete(void) {
    if (!s_smode.pending) return;
    canvas_state_t *c = canvas_state_find(s_smode.owner);
    if (s_smode.pending_alt) {
        if (!c) {
            s_smode.pending = false;
            s_smode.owner = 0;
            s_smode.owner_resize_unacked = false;
            ESP_LOGW(TAG, "screen mode: owner canvas gone before the switch, staying on the base screen");
            return;
        }
        if (c->committed_fresh && screen_mode_at_alt(c)) {
            screen_mode_apply(true, "owner presented");
        }
    } else {
        int bw, bh;
        screen_mode_base_size(&bw, &bh);
        if (!c || !c->is_visible) {
            screen_mode_apply(false, "owner gone");
        } else if (c->committed_fresh && c->active_width <= bw && c->active_height <= bh) {
            screen_mode_apply(false, "owner presented");
        }
    }
}

// SET_SCREEN_MODE. 0x0 (or the base size) asks for the base screen. The last
// request wins.
static void screen_mode_request(uint16_t owner, uint16_t w, uint16_t h, uint8_t flags) {
    int bw, bh;
    screen_mode_base_size(&bw, &bh);
    const bool want_alt = (w != 0 && h != 0 && !(w == bw && h == bh));
    if (want_alt) {
        if (!screen_mode_alt_ok(w, h)) {
            ESP_LOGW(TAG, "SET_SCREEN_MODE: %ux%u is not a mode on the %dx%d screen", w, h, bw, bh);
            return;
        }
        if (!canvas_state_find(owner)) {
            ESP_LOGW(TAG, "SET_SCREEN_MODE: owner canvas %u not found", owner);
            return;
        }
        s_smode.alt_w = w;
        s_smode.alt_h = h;
    }
    s_smode.late_owner = 0;
    ESP_LOGI(TAG, "SET_SCREEN_MODE: owner=%u %ux%u flags=0x%02x (now %s%s)",
             owner, w, h, flags, s_smode.alt ? "alternate" : "base",
             s_smode.pending ? ", a switch pending" : "");

    if (want_alt == s_smode.alt) {
        // Already in that mode. Drop a pending switch the other way, and
        // (alternate) hand the screen to this owner.
        s_smode.pending = false;
        if (want_alt && owner != s_smode.owner) {
            s_smode.owner = owner;
            s_smode.owner_resize_unacked = false;
            s_smode.owner_unshowable_since_ms = 0;
        }
        return;
    }

    s_smode.pending = true;
    s_smode.pending_alt = want_alt;
    s_smode.pending_since_ms = screen_mode_now_ms();
    // Going back, the canvas to wait for is the one on screen now.
    if (want_alt && owner != s_smode.owner) {
        s_smode.owner = owner;
        s_smode.owner_resize_unacked = false;
    }
    screen_mode_try_complete();
}

// A canvas is hidden or about to be deleted. If it owns the alternate
// screen, the screen goes back now.
static void screen_mode_owner_leaving(uint16_t canvas_id, const char *why) {
    if (canvas_id != 0 && canvas_id == s_smode.late_owner) s_smode.late_owner = 0;
    if (canvas_id == 0 || canvas_id != s_smode.owner) return;
    if (s_smode.alt) {
        screen_mode_apply(false, why);
    } else if (s_smode.pending && s_smode.pending_alt) {
        s_smode.pending = false;
        s_smode.owner = 0;
        s_smode.owner_resize_unacked = false;
        ESP_LOGI(TAG, "screen mode: switch cancelled (%s)", why);
    }
}

// Render task: give up waiting after SCREEN_MODE_WAIT_MS, and leave the
// alternate screen when the owner has had nothing to show for as long.
static void screen_mode_poll(void) {
    const uint32_t now = screen_mode_now_ms();
    if (s_smode.pending) {
        if (now - s_smode.pending_since_ms < SCREEN_MODE_WAIT_MS) return;
        screen_mode_apply(s_smode.pending_alt, "timed out");
        s_smode.force_render = true;
        return;
    }
    if (!s_smode.alt) return;
    if (screen_mode_owner_showable()) {
        s_smode.owner_unshowable_since_ms = 0;
        return;
    }
    if (s_smode.owner_unshowable_since_ms == 0) {
        s_smode.owner_unshowable_since_ms = now ? now : 1;
        return;
    }
    if (now - s_smode.owner_unshowable_since_ms < SCREEN_MODE_WAIT_MS) return;
    canvas_state_t *c = canvas_state_find(s_smode.owner);
    ESP_LOGW(TAG, "screen mode: owner %u has shown no %ux%u frame for %lums (%s), "
             "back to the base screen", s_smode.owner, s_smode.alt_w, s_smode.alt_h,
             (unsigned long)(now - s_smode.owner_unshowable_since_ms),
             !c ? "gone" : !c->is_visible ? "hidden" :
             !screen_mode_at_alt(c) ? "wrong size" : "no frame");
    const uint16_t late = c ? s_smode.owner : 0;
    screen_mode_apply(false, "owner unshowable");
    s_smode.late_owner = late;
    s_smode.force_render = true;
}

// Render task: bring the screen sprite to the size of the current mode. The
// cursor keeps its place on the screen (scaled by the ratio of the sizes)
// until the next input event sets it in the new coordinates.
static void screen_mode_fit_screen(void) {
    int w, h;
    if (s_smode.alt) {
        w = s_smode.alt_w;
        h = s_smode.alt_h;
    } else {
        screen_mode_base_size(&w, &h);
    }
    const int ow = g_lgfx->width();
    const int oh = g_lgfx->height();
    if (ow == w && oh == h) return;
    if (shm_display_set_screen_size((uint16_t)w, (uint16_t)h) != 0) return;
    if (ow > 0 && oh > 0) {
        g_cursor_x = g_cursor_x * w / ow;
        g_cursor_y = g_cursor_y * h / oh;
    }
    g_cursor_drawn = false;
}

// The canvas whose frame is the picture on the alternate screen, for
// EXPORT_FRAME; NULL on the base screen.
static LGFX_Sprite* screen_mode_picture(void) {
    if (!s_smode.alt || !screen_mode_owner_showable()) return NULL;
    return canvas_state_find(s_smode.owner)->render_buffer;
}

// Render task, one frame. Returns true when the frame is handled here (drawn
// on the alternate screen, or the previous picture held), false when
// the usual composite of the base screen should run.
static bool screen_mode_render_frame(void) {
    screen_mode_poll();
    const bool forced = s_smode.force_render;
    s_smode.force_render = false;
    if (s_smode.pending && !forced) return true;  // hold the previous picture
    screen_mode_fit_screen();
    if (!s_smode.alt) return false;

    canvas_state_t *c = canvas_state_find(s_smode.owner);
    if (!screen_mode_owner_showable()) {
        // Nothing at this size yet. Hold the picture, unless the wait has
        // already run out: then show what the owner has (or black).
        if (!forced) return true;
        if (!c || !c->render_buffer) {
            g_lgfx->fillScreen(0x00);
            return true;
        }
    }
    c->dirty = false;
    c->render_buffer->pushSprite(g_lgfx, 0, 0);
    // The system's own canvases (z at or above SCREEN_MODE_SYSTEM_OVERLAY_Z,
    // the core's FMRB_GFX_Z_SYSTEM_OVERLAY: the kana-kanji conversion line)
    // stay above the owner's picture, as display_local does on the devices.
    for (size_t i = 0; i < g_canvas_count; i++) {
        canvas_state_t *o = &g_canvases[i];
        if (o == c || o->z_order < SCREEN_MODE_SYSTEM_OVERLAY_Z) continue;
        if (!o->is_visible || !o->render_buffer) continue;
        o->dirty = false;
        if (o->use_transparent) {
            o->render_buffer->pushSprite(g_lgfx, o->push_x, o->push_y, o->transparent_color);
        } else {
            o->render_buffer->pushSprite(g_lgfx, o->push_x, o->push_y);
        }
    }
    if (g_cursor_visible && g_cursor_sprite) {
        // The owner's frame is copied anew every frame, so the cursor is drawn
        // on the screen itself and needs no saved background.
        g_cursor_sprite->pushSprite(g_lgfx, g_cursor_x, g_cursor_y, CURSOR_TRANSPARENT_COLOR);
    }
    return true;
}
#endif  // CONFIG_IDF_TARGET_LINUX

// Composite a single sub-rect of canvas->render_buffer onto dst (8bpp RGB332).
// LovyanGFX's LGFXBase::pushImage overwrites pixelcopy_t::src_bitwidth at entry,
// which breaks sub-rect copies whose source stride differs from the region
// width. To stay independent of that quirk we do the row-by-row copy manually.
// dst stride is taken from dst->width() (= bitwidth for 8bpp).
static void composite_region(LGFX_Sprite* dst, const canvas_state_t* canvas,
                             const fmrb_link_graphics_composite_region_t* r) {
    const uint8_t* src_buf = (const uint8_t*)canvas->render_buffer->getBuffer();
    uint8_t* dst_buf = (uint8_t*)dst->getBuffer();
    if (!src_buf || !dst_buf) return;

    const int32_t src_stride = canvas->render_buffer->width();
    const int32_t dst_stride = dst->width();
    const int32_t dst_w = dst->width();
    const int32_t dst_h = dst->height();
    const int32_t src_w = canvas->render_buffer->width();
    const int32_t src_h = canvas->render_buffer->height();

    int32_t sx = r->src_x;
    int32_t sy = r->src_y;
    int32_t dx = canvas->push_x + r->dst_x;
    int32_t dy = canvas->push_y + r->dst_y;
    int32_t w  = r->w;
    int32_t h  = r->h;

    // Clip against source bounds
    if (sx < 0) { w += sx; dx -= sx; sx = 0; }
    if (sy < 0) { h += sy; dy -= sy; sy = 0; }
    if (sx + w > src_w) w = src_w - sx;
    if (sy + h > src_h) h = src_h - sy;
    // Clip against destination bounds
    if (dx < 0) { w += dx; sx -= dx; dx = 0; }
    if (dy < 0) { h += dy; sy -= dy; dy = 0; }
    if (dx + w > dst_w) w = dst_w - dx;
    if (dy + h > dst_h) h = dst_h - dy;
    if (w <= 0 || h <= 0) return;

    if (r->use_transparent) {
        const uint8_t key = canvas->transparent_color;
        for (int32_t y = 0; y < h; y++) {
            const uint8_t* sp = src_buf + (sy + y) * src_stride + sx;
            uint8_t* dp = dst_buf + (dy + y) * dst_stride + dx;
            for (int32_t x = 0; x < w; x++) {
                uint8_t px = sp[x];
                if (px != key) dp[x] = px;
            }
        }
    } else {
        for (int32_t y = 0; y < h; y++) {
            const uint8_t* sp = src_buf + (sy + y) * src_stride + sx;
            uint8_t* dp = dst_buf + (dy + y) * dst_stride + dx;
            memcpy(dp, sp, (size_t)w);
        }
    }
}

// Render all canvases to screen in Z-order
// Composite every visible canvas (and the cursor) into the background
// canvas's render buffer and hand that buffer back. Split out of
// render_frame so EXPORT_FRAME can take the same picture without
// pushing it to the display from another task. Call with the canvas
// mutex held. NULL means there is nothing to show yet.
//
// with_cursor false leaves the pointer out, for a picture that is being
// saved rather than shown -- the device's own export takes the framebuffer
// before the cursor is baked in, and this keeps the two the same. It also
// keeps the export from overwriting the saved background the render path
// restores the cursor from.
// Does this build carry the extra efont cuts (16px, the 12px bold, and 10px)?
//
// It does, on WROVER as well, and that was a measurement rather than a taste:
// the 16px and bold cuts added 776160 bytes to the image (834144 -> 1610304,
// doc/picorabbit/report/p6.md in fmruby-core), and the 10px cut (for
// set_font(:ja, 10), doc/area512_compat A4a) another 226176 (1629040 ->
// 1855216). That leaves 192784 bytes (9%) of the 2000K app partition free:
// a little under the 200KB line p6 pinned, which the user accepted on
// 2026-12-06 for the 10px cut, no more fonts being planned. The cost is real
// -- the image is more than double, and so is the time to flash it -- so
// this is the switch to flip if the partition ever gets tight: at 0 the
// three cuts are dropped, a 16px or 10px request draws 12 and a bold request
// draws the regular cut. The Ruby side carries a table of the same shape
// (FmrbGfx::FONT_AVAILABLE), and it has to be edited to match.
#define FMRB_FONT_JA_EXTRA 1

#if FMRB_PARTIAL_PRESENT == 2
static LGFX_Sprite* s_pp_compose_into = nullptr;   // the check's own buffer
#endif

static LGFX_Sprite* compose_screen_buffer(bool with_cursor = true) {
    if (g_canvas_count == 0) {
        return NULL;  // No canvases to render
    }

    // Hold the boot screen until the core actually has a frame to show.
    // Canvases are created several seconds before the desktop draws anything,
    // and compositing an untouched canvas paints the display black for that
    // whole stretch. Waiting for the first present() keeps graphics_task's boot
    // text up until the desktop takes over. Wipe once at that hand-off, because
    // the canvas is smaller than the display and would otherwise leave boot
    // text in the margins.
    if (!s_first_present_seen) {
        return NULL;
    }
    if (!s_boot_screen_cleared) {
        g_lgfx->fillScreen(0x00);
        s_boot_screen_cleared = true;
    }

    // Sort canvases by Z-order (low to high)
    canvas_sort_by_zorder();

    // Find background canvas: lowest z_order canvas with a valid render buffer.
    // Prefer visible canvas, but fall back to any canvas with a buffer so that
    // the display shows content even before the first present() is received.
    canvas_state_t* bg_canvas = NULL;
    for (size_t i = 0; i < g_canvas_count; i++) {
        if (g_canvases[i].render_buffer) {
            bg_canvas = &g_canvases[i];
            break;
        }
    }
    if (!bg_canvas) {
        return NULL;  // No canvas with buffer ready yet
    }
    LGFX_Sprite* screen_buffer = bg_canvas->render_buffer;
#if FMRB_PARTIAL_PRESENT == 2
    if (s_pp_compose_into) screen_buffer = s_pp_compose_into;
#endif
    const int screen_w = screen_buffer->width();
    const int screen_h = screen_buffer->height();

    // The topmost visible canvas that covers the whole screen with opaque
    // content (e.g. a fullscreen app): everything below it, the bg_canvas
    // included, would be entirely overwritten, so none of it is copied.
    size_t first = 0;
    bool bg_fully_covered = false;
    for (size_t i = g_canvas_count; i-- > 0;) {
        canvas_state_t* canvas = &g_canvases[i];
        if (canvas == bg_canvas) continue;
        if (!canvas->is_visible || !canvas->render_buffer) continue;
#if defined(CONFIG_IDF_TARGET_LINUX)
        if (screen_mode_hide_on_base(canvas)) continue;
#endif
        if (canvas->region_count != 0) continue;
        if (canvas->use_transparent) continue;
        if (canvas->push_x != 0 || canvas->push_y != 0) continue;
        if (canvas->active_width < screen_w || canvas->active_height < screen_h) continue;
        bg_fully_covered = true;
        first = i;
        break;
    }

    // Restore background canvas from draw_buffer before compositing.
    // This clears any previously composited window pixels that would
    // otherwise remain as ghost images when windows are moved.
    if (bg_canvas->draw_buffer && !bg_fully_covered) {
        bg_canvas->draw_buffer->pushSprite(screen_buffer, 0, 0);
    }
    taskYIELD();  // Yield after heavy background copy to avoid WDT

    // Composite all other visible canvases onto the background canvas
    for (size_t i = first; i < g_canvas_count; i++) {
        canvas_state_t* canvas = &g_canvases[i];
        if (canvas == bg_canvas) continue;
#if defined(CONFIG_IDF_TARGET_LINUX)
        if (screen_mode_hide_on_base(canvas)) continue;
#endif
        if (canvas->is_visible && canvas->render_buffer) {
            ESP_LOGD(TAG, "Composite canvas ID=%u to screen buffer at (%d,%d), active_size=%dx%d, z_order=%d, regions=%u",
                    canvas->canvas_id, canvas->push_x, canvas->push_y,
                    canvas->active_width, canvas->active_height, canvas->z_order,
                    canvas->region_count);
            canvas->dirty = false;

            if (canvas->region_count > 0) {
                // Sub-rect compositing: only the listed regions are copied,
                // each with its own transparent/opaque mode. The rest of the
                // active area is not touched.
                for (uint8_t r = 0; r < canvas->region_count; r++) {
                    composite_region(screen_buffer, canvas, &canvas->regions[r]);
                }
            } else if (canvas->use_transparent) {
                // Full-area transparent compositing (fallback when no regions set)
                canvas->render_buffer->pushSprite(screen_buffer, canvas->push_x, canvas->push_y, canvas->transparent_color);
            } else {
                // Full-area opaque memcpy fast path
                canvas->render_buffer->pushSprite(screen_buffer, canvas->push_x, canvas->push_y);
            }
            taskYIELD();  // Yield after each canvas composite to avoid WDT
        }
    }

    // Save background under cursor, then draw cursor on screen_buffer
    if (with_cursor && g_cursor_visible && g_cursor_sprite && g_cursor_save) {
        // Save the 16x16 area that cursor will overwrite
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                int sx = g_cursor_x + x;
                int sy = g_cursor_y + y;
                if (sx >= 0 && sx < screen_buffer->width() && sy >= 0 && sy < screen_buffer->height()) {
                    g_cursor_save->drawPixel(x, y, screen_buffer->readPixel(sx, sy));
                }
            }
        }
        g_cursor_save_x = g_cursor_x;
        g_cursor_save_y = g_cursor_y;

        // Draw cursor on top of everything
        g_cursor_sprite->pushSprite(screen_buffer, g_cursor_x, g_cursor_y, CURSOR_TRANSPARENT_COLOR);
        g_cursor_drawn = true;
        ESP_LOGD(TAG, "Cursor drawn at (%d, %d)", g_cursor_x, g_cursor_y);
    }

    return screen_buffer;
}

#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
// Write one composited frame out as a 24-bit BMP.
//
// Only the simulator does this: EXPORT_FRAME exists so a deck can be saved as
// pictures, and only here is there a host filesystem to leave them on. BMP
// rather than PNG because an uncompressed bottom-up bitmap is forty lines of
// code and needs no image library; the RGB332 -> RGB888 expansion is the same
// one tools/fmrb_screenshot.py uses, so an exported slide and a screenshot of
// the same slide are byte-identical pictures.
static bool export_frame_bmp(LGFX_Sprite *src, const char *path)
{
    const int w = src->width();
    const int h = src->height();
    if (w <= 0 || h <= 0) return false;

    const int row_bytes = w * 3;
    const int pad = (4 - (row_bytes % 4)) % 4;
    const uint32_t data_size = (uint32_t)(row_bytes + pad) * (uint32_t)h;
    const uint32_t file_size = 54 + data_size;

    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "EXPORT_FRAME: cannot open %s", path);
        return false;
    }

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = (uint8_t)(file_size); hdr[3] = (uint8_t)(file_size >> 8);
    hdr[4] = (uint8_t)(file_size >> 16); hdr[5] = (uint8_t)(file_size >> 24);
    hdr[10] = 54;                       // pixel data offset
    hdr[14] = 40;                       // BITMAPINFOHEADER size
    hdr[18] = (uint8_t)(w); hdr[19] = (uint8_t)(w >> 8);
    hdr[20] = (uint8_t)(w >> 16); hdr[21] = (uint8_t)(w >> 24);
    hdr[22] = (uint8_t)(h); hdr[23] = (uint8_t)(h >> 8);
    hdr[24] = (uint8_t)(h >> 16); hdr[25] = (uint8_t)(h >> 24);
    hdr[26] = 1;                        // planes
    hdr[28] = 24;                       // bits per pixel
    hdr[34] = (uint8_t)(data_size); hdr[35] = (uint8_t)(data_size >> 8);
    hdr[36] = (uint8_t)(data_size >> 16); hdr[37] = (uint8_t)(data_size >> 24);
    fwrite(hdr, 1, sizeof(hdr), f);

    // BMP rows run bottom-up, and each pixel is stored blue first.
    //
    // The source row is read as rgb332 explicitly: readPixel hands back
    // RGB565 whatever the sprite's own depth is, and a round trip through
    // 565 does not reproduce the *255/7 expansion the screenshot tool uses,
    // so the two pictures of one frame would differ everywhere.
    uint8_t *row = (uint8_t *)malloc((size_t)row_bytes + pad);
    uint8_t *raw = (uint8_t *)malloc((size_t)w);
    if (!row || !raw) {
        if (row) free(row);
        if (raw) free(raw);
        fclose(f);
        return false;
    }
    memset(row, 0, (size_t)row_bytes + pad);
    for (int y = h - 1; y >= 0; y--) {
        src->readRect(0, y, w, 1, (lgfx::rgb332_t *)raw);
        for (int x = 0; x < w; x++) {
            uint8_t c = raw[x];
            row[x * 3 + 0] = (uint8_t)((c & 0x03) * 255 / 3);          // blue
            row[x * 3 + 1] = (uint8_t)(((c >> 2) & 0x07) * 255 / 7);   // green
            row[x * 3 + 2] = (uint8_t)(((c >> 5) & 0x07) * 255 / 7);   // red
        }
        fwrite(row, 1, (size_t)row_bytes + pad, f);
    }
    free(raw);
    free(row);
    fclose(f);
    return true;
}

// Make every directory on the way to the file, so an app only has to name
// where it wants the picture. The core's own mkdir cannot reach this
// filesystem: in the simulator the two sides do not share one.
static void export_frame_mkdirs(const char *path)
{
    char buf[256];
    size_t n = strlen(path);
    if (n >= sizeof(buf)) return;
    memcpy(buf, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (buf[i] != '/') continue;
        buf[i] = '\0';
        mkdir(buf, 0777);
        buf[i] = '/';
    }
}
#endif

#if FMRB_PARTIAL_PRESENT == 2
// The check (a build with FMRB_PARTIAL_PRESENT=2): composite the whole frame
// into a buffer of its own and compare it with what is on the display, pixel
// by pixel. The counts are printed every 5 s; BAD has to stay 0.
typedef struct { uint32_t n, max; uint64_t sum; } pp_time_t;
static struct {
    pp_time_t part, full;       // frames that drew, microseconds
    uint32_t still, px;
    uint32_t last_ms;
    uint32_t checked, raced, bad;                   // since the last print
    uint32_t all_checked, all_raced, all_bad;
} s_pp;

static void pp_time(pp_time_t *t, uint32_t us) {
    t->n++;
    t->sum += us;
    if (us > t->max) t->max = us;
}

static unsigned long pp_avg(const pp_time_t *t) {
    return t->n ? (unsigned long)(t->sum / t->n) : 0;
}

static void pp_check(const pp_scene_t *sc) {
    static LGFX_Sprite* ref = nullptr;
    static uint8_t* mem = nullptr;
    static uint32_t logged = 0;
    if (ref && (ref->width() != sc->w || ref->height() != sc->h)) {
        delete ref;
        ref = nullptr;
        free(mem);
    }
    if (!ref) {
#ifdef CONFIG_IDF_TARGET_LINUX
        mem = (uint8_t*)malloc((size_t)sc->w * sc->h + sc->w);
#else
        mem = (uint8_t*)heap_caps_malloc((size_t)sc->w * sc->h + sc->w, MALLOC_CAP_SPIRAM);
#endif
        if (!mem) return;
        ref = new LGFX_Sprite();
        ref->setColorDepth(8);
        ref->setBuffer(mem, sc->w, sc->h, 8);
    }
    s_pp_compose_into = ref;
    compose_screen_buffer(false);
    s_pp_compose_into = nullptr;
    // The cursor where this frame had it (the handler moves it any time).
    const pp_overlay_t *c = &sc->cursor;
    if (c->sprite) c->sprite->pushSprite(ref, c->x, c->y, c->key);

    uint8_t* row = mem + (size_t)sc->w * sc->h;
    uint32_t diff = 0;
    int x0 = sc->w, y0 = sc->h, x1 = -1, y1 = -1;
    const int w = sc->w < g_lgfx->width() ? sc->w : g_lgfx->width();
    const int h = sc->h < g_lgfx->height() ? sc->h : g_lgfx->height();
    for (int y = 0; y < h; y++) {
        g_lgfx->readRect(0, y, w, 1, (lgfx::rgb332_t*)row);
        const uint8_t* want = mem + (size_t)y * sc->w;
        if (memcmp(row, want, (size_t)w) == 0) continue;
        for (int x = 0; x < w; x++) {
            if (row[x] == want[x]) continue;
            diff++;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    }
    // A command drew on the background (or the display) since this frame took
    // it in: the two pictures are of different moments. Another frame follows.
    if (pp_state->bg_touched || pp_state->screen_touched || pp_state->drawing == PP_SCREEN ||
        (pp_state->drawing != 0 && pp_state->drawing == pp_state->bg_id)) {
        s_pp.raced++;
        return;
    }
    s_pp.checked++;
    if (!diff) return;
    s_pp.bad++;
    const pp_rect_t* r;
    const int n = pp_last_rects(&r);
    if (logged++ < 200) {
        ESP_LOGE(TAG, "PP CHECK: %lu pixels differ in (%d,%d)-(%d,%d); drew %d rects, first (%d,%d)-(%d,%d)",
                 (unsigned long)diff, x0, y0, x1, y1, n, n ? r[0].x0 : 0, n ? r[0].y0 : 0,
                 n ? r[0].x1 : 0, n ? r[0].y1 : 0);
    }
}

static void pp_report(void) {
    const uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (now - s_pp.last_ms < 5000) return;
    s_pp.last_ms = now;
    s_pp.all_checked += s_pp.checked;
    s_pp.all_raced += s_pp.raced;
    s_pp.all_bad += s_pp.bad;
    ESP_LOGI(TAG, "PP %s: drew part n=%lu avg=%lu max=%lu px=%lu%%, whole n=%lu avg=%lu max=%lu us, still=%lu",
             pp_state->on ? "partial" : "whole",
             (unsigned long)s_pp.part.n, pp_avg(&s_pp.part), (unsigned long)s_pp.part.max,
             s_pp.part.n ? (unsigned long)(s_pp.px / s_pp.part.n) : 0,
             (unsigned long)s_pp.full.n, pp_avg(&s_pp.full), (unsigned long)s_pp.full.max,
             (unsigned long)s_pp.still);
    ESP_LOGI(TAG, "PP check: frames=%lu raced=%lu BAD=%lu (total %lu / %lu / %lu)",
             (unsigned long)s_pp.checked, (unsigned long)s_pp.raced, (unsigned long)s_pp.bad,
             (unsigned long)s_pp.all_checked, (unsigned long)s_pp.all_raced, (unsigned long)s_pp.all_bad);
    memset(&s_pp.part, 0, sizeof(s_pp.part));
    memset(&s_pp.full, 0, sizeof(s_pp.full));
    s_pp.still = s_pp.px = s_pp.checked = s_pp.raced = s_pp.bad = 0;
}
#endif

// One frame of what changed. False: draw the whole frame instead.
//
// Everything that decides the picture has to be in the layers, the cursor or a
// pp_note / pp_force: what is left out is not seen as a change, and the old
// picture stays on the display.
static bool pp_render_frame(void) {
    if (pp_state->on != pp_state->want) {
        pp_state->on = pp_state->want;
        // A whole frame uses the background's render buffer as the screen.
        pp_state->bg_id = 0;
        pp_force();
        ESP_LOGI(TAG, "partial present: %s", pp_state->on ? "on" : "off (whole frames)");
    }
#if FMRB_PARTIAL_PRESENT == 2
    pp_report();
#endif
    if (!pp_state->on || g_canvas_count == 0 || !s_first_present_seen) return false;
#if FMRB_PARTIAL_PRESENT == 2
    const uint32_t t0 = (uint32_t)fmrb_now_us();
#endif
    if (!s_boot_screen_cleared) {
        g_lgfx->fillScreen(0x00);
        s_boot_screen_cleared = true;
        pp_force();
    }

    canvas_sort_by_zorder();
    canvas_state_t* bg = nullptr;
    for (size_t i = 0; i < g_canvas_count && !bg; i++) {
        if (g_canvases[i].render_buffer) bg = &g_canvases[i];
    }
    if (!bg) return true;
    const int w = bg->active_width, h = bg->active_height;
    pp_scene_t sc = {};
    sc.layers = pp_begin(w, h);
    if (!sc.layers) return false;
    sc.display = g_lgfx;
    sc.w = w;
    sc.h = h;

    // The canvas everything below is hidden by, as compose_screen_buffer
    // finds it.
    size_t first = 0;
    bool covered = false;
    for (size_t i = g_canvas_count; i-- > 0 && !covered;) {
        const canvas_state_t* c = &g_canvases[i];
        if (c == bg || !c->is_visible || !c->render_buffer) continue;
#if defined(CONFIG_IDF_TARGET_LINUX)
        if (screen_mode_hide_on_base(c)) continue;
#endif
        if (c->region_count != 0 || c->use_transparent || c->push_x != 0 || c->push_y != 0) continue;
        if (c->active_width < w || c->active_height < h) continue;
        covered = true;
        first = i;
    }

    // The background is shown as it is drawn: take in what the commands have
    // drawn since the last frame. Its render buffer holds what is shown.
    if (bg->canvas_id != pp_state->bg_id) {
        canvas_state_t* old = canvas_state_find(pp_state->bg_id);
        if (old) {
            // An ordinary canvas now; its presents were left to this function.
            old->draw_buffer->pushSprite(old->render_buffer, 0, 0);
        }
        pp_state->bg_id = bg->canvas_id;
        pp_state->bg_touched = true;
        pp_force();
    }
    if (!covered && pp_state->bg_touched) {
        pp_state->bg_touched = false;
        pp_commit(bg->canvas_id, (const uint8_t*)bg->draw_buffer->getBuffer(),
                  (uint8_t*)bg->render_buffer->getBuffer(), w, h);
    }
    if (pp_state->screen_touched) {
        pp_state->screen_touched = false;
        pp_force();
    }

    for (size_t i = first; i < g_canvas_count && sc.count < PP_MAX_LAYERS; i++) {
        canvas_state_t* c = &g_canvases[i];
        const bool is_bg = (c == bg);
        if (is_bg ? covered : (!c->is_visible || !c->render_buffer)) continue;
#if defined(CONFIG_IDF_TARGET_LINUX)
        if (!is_bg && screen_mode_hide_on_base(c)) continue;
#endif
        c->dirty = false;
        pp_layer_t* l = &sc.layers[sc.count++];
        l->buf = (const uint8_t*)c->render_buffer->getBuffer();
        l->id = c->canvas_id;
        l->w = (int16_t)c->active_width;
        l->h = (int16_t)c->active_height;
        if (is_bg) continue;   // at the origin, opaque, whole, whatever it asks
        l->x = c->push_x;
        l->y = c->push_y;
        l->keyed = c->use_transparent;
        l->key = c->transparent_color;
        l->region_count = c->region_count;
        memcpy(l->regions, c->regions, (size_t)c->region_count * sizeof(l->regions[0]));
    }
    if (g_cursor_visible && g_cursor_sprite) {
        pp_overlay_t* o = &sc.cursor;
        o->sprite = g_cursor_sprite;
        o->x = (int16_t)g_cursor_x;
        o->y = (int16_t)g_cursor_y;
        o->w = o->h = 16;
        o->key = CURSOR_TRANSPARENT_COLOR;
    }

    const int32_t px = pp_render(&sc);
#if FMRB_PARTIAL_PRESENT == 2
    const uint32_t us = (uint32_t)fmrb_now_us() - t0;
    if (px == 0) s_pp.still++;
    else if (px >= (int32_t)w * h) pp_time(&s_pp.full, us);
    else {
        pp_time(&s_pp.part, us);
        s_pp.px += (uint32_t)(px * 100 / ((int32_t)w * h));
    }
    // Every frame that drew, and now and then one that found nothing to draw.
    static uint32_t still;
    if (px != 0 || ++still % 10 == 0) pp_check(&sc);
#endif
    if (px) taskYIELD();
    return true;
}

static void graphics_handler_render_frame_internal() {
#if defined(CONFIG_IDF_TARGET_LINUX)
    if (!s_first_present_seen) return;  // the boot screen stays (compose_screen_buffer)
    if (screen_mode_render_frame()) {
        pp_force();   // the display was drawn on, or changed size
        return;
    }
#endif
    if (pp_render_frame()) return;
    LGFX_Sprite* screen_buffer = compose_screen_buffer();
    if (!screen_buffer) {
        return;
    }

    // Push the complete screen buffer (with cursor) to g_lgfx in a single transfer
    screen_buffer->pushSprite(g_lgfx, 0, 0);
    taskYIELD();  // Yield after final screen push to avoid WDT
    ESP_LOGD(TAG, "Screen buffer pushed to display");
}

// The sprite image an image target names, or NULL (and the target cleared)
// when the image is gone.
static LovyanGFX* image_target_sprite(sprite_image_id_t *target) {
    LGFX_Sprite *spr = (LGFX_Sprite*)sprite_manager_get_image_sprite(*target);
    if (spr) return spr;
    ESP_LOGE(TAG, "Sprite image %u not found", *target);
    *target = 0;
    return nullptr;
}

// Resolve drawing target from canvas_id, with sprite image override: while
// the canvas (or the screen) has an image target, its drawing goes to that
// sprite image. Other canvases' drawing is not affected.
static LovyanGFX* resolve_draw_target(uint16_t canvas_id) {
    if (canvas_id == FMRB_CANVAS_SCREEN) {
        if (g_screen_image_target != 0) {
            LovyanGFX* spr = image_target_sprite(&g_screen_image_target);
            if (spr) return spr;
        }
        PP_DRAWS_ON(PP_SCREEN);
        return g_lgfx;
    }
    canvas_state_t* canvas = canvas_state_find(canvas_id);
    if (canvas) {
        if (canvas->image_target != 0) {
            LovyanGFX* spr = image_target_sprite(&canvas->image_target);
            if (spr) return spr;
        }
        canvas->dirty = true;
        PP_DRAWS_ON(canvas_id);
        return canvas->draw_buffer;
    }
    ESP_LOGE(TAG, "Canvas %u not found", canvas_id);
    return nullptr;
}

// Where a tile goes: the canvas, or the sprite image it is drawing into. The
// screen itself is not a sprite and takes no tiles.
static LGFX_Sprite* resolve_tile_target(uint16_t canvas_id) {
    if (canvas_id == FMRB_CANVAS_SCREEN) {
        ESP_LOGE(TAG, "Tile: screen target not supported");
        return nullptr;
    }
    return static_cast<LGFX_Sprite*>(resolve_draw_target(canvas_id));
}

extern "C" int graphics_handler_init(void) {
    // Prevent multiple initializations
    if (g_graphics_initialized) {
        ESP_LOGE(TAG, "Graphics handler already initialized, ignoring request");
        return 0;  // Return success to avoid breaking caller
    }

    // Note: Canvas memory pool is initialized in init_display_callback() with actual display dimensions

    // Get LGFX instance from display interface
    g_lgfx = (LovyanGFX*)DISPLAY_INTERFACE->get_lgfx();
    if (!g_lgfx) {
        ESP_LOGE(TAG, "LGFX instance not created");
        return -1;
    }

    g_lgfx->setAutoDisplay(false);

    // Create mutex for canvas state protection
    g_canvas_mutex = xSemaphoreCreateMutex();
    if (!g_canvas_mutex) {
        ESP_LOGE(TAG, "Failed to create canvas mutex");
        return -1;
    }

    if (!pp_init()) {
        ESP_LOGE(TAG, "No memory for the partial present state");
        return -1;
    }

    // Initialize cursor sprite (16x16 arrow)
    g_cursor_sprite = new LGFX_Sprite(g_lgfx);
    g_cursor_sprite->setColorDepth(8);  // 8-bit color
    g_cursor_sprite->createSprite(16, 16);
    g_cursor_sprite->clear(CURSOR_TRANSPARENT_COLOR);

    // Initialize cursor background save sprite (16x16)
    g_cursor_save = new LGFX_Sprite(g_lgfx);
    g_cursor_save->setColorDepth(8);
    g_cursor_save->createSprite(16, 16);
    g_cursor_drawn = false;

    // Draw cursor pattern
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            uint32_t color;
            switch (cursor_pattern[y][x]) {
                case 1: color = 0xFFFFFF; break;  // White outline
                case 2: color = 0x000000; break;  // Black body
                default: color = CURSOR_TRANSPARENT_COLOR; break;  // Transparent
            }
            g_cursor_sprite->drawPixel(x, y, color);
        }
    }

    // Initialize sprite system
    if (fmrb_sprite_pool_init(0) != 0) {
        ESP_LOGW(TAG, "Sprite pool init failed (non-fatal)");
    }
    sprite_manager_init();
    gfx_vm_init();

    g_graphics_initialized = true;  // Mark as initialized
    ESP_LOGI(TAG, "Graphics handler initialized with screen buffer (%dx%d)",
              (int)g_lgfx->width(), (int)g_lgfx->height());
    ESP_LOGI(TAG, "Cursor sprite initialized (16x16) at position (%d, %d)", g_cursor_x, g_cursor_y);
    return 0;
}

extern "C" void graphics_handler_cleanup(void) {
    // Disable rendering first (checked by render_frame)
    g_graphics_initialized = false;
    g_lgfx = nullptr;  // Invalidate pointer to prevent stale access from render loop

    // Clean up sprite system
    sprite_manager_cleanup();
    fmrb_sprite_pool_deinit();
    g_screen_image_target = 0;

    // Free any uploaded 1bpp masks.
    for (int i = 0; i < MAX_MASK_STORE; i++) {
        if (g_mask_store[i].in_use) {
            mask_store_free_entry(&g_mask_store[i]);
        }
    }

    // Delete all canvases
    while (g_canvas_count > 0) {
        canvas_state_free(&g_canvases[0]);
    }

    // Delete cursor sprites
    if (g_cursor_sprite) {
        delete g_cursor_sprite;
        g_cursor_sprite = nullptr;
    }
    if (g_cursor_save) {
        delete g_cursor_save;
        g_cursor_save = nullptr;
    }
    g_cursor_drawn = false;
    ESP_LOGI(TAG, "Cursor sprites deleted");

    // Delete mutex
    if (g_canvas_mutex) {
        vSemaphoreDelete(g_canvas_mutex);
        g_canvas_mutex = nullptr;
    }

    g_current_target = FMRB_CANVAS_SCREEN;
    g_next_canvas_id = 1;  // Reset canvas ID counter

    ESP_LOGI(TAG, "Graphics handler cleaned up");
}

// SDL_Renderer function removed - not needed in abstracted interface

extern "C" void graphics_handler_render_frame(void) {
    if (!g_lgfx || !g_graphics_initialized) {
        return;
    }
    if (xSemaphoreTake(g_canvas_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        graphics_handler_render_frame_internal();
        xSemaphoreGive(g_canvas_mutex);
    } else {
        ESP_LOGD(TAG, "render_frame: mutex timeout, skipping frame");
    }
}

// Use comm_interface send_ack function
// (No forward declaration needed - using COMM_INTERFACE macro)

static int process_command(uint8_t msg_type, uint8_t cmd_type, uint8_t seq, const uint8_t *data, size_t size);

extern "C" int graphics_handler_process_command(uint8_t msg_type, uint8_t cmd_type, uint8_t seq, const uint8_t *data, size_t size) {
    if (!pp_state) return -1;   // not initialized
    int ret = process_command(msg_type, cmd_type, seq, data, size);
    if (ret < 0 && cmd_type == FMRB_LINK_GFX_CREATE_IMAGE_FROM_FILE) {
        // The core waits for the image id, and for seconds when nothing comes:
        // id 0 says at once that there is no image, as the core's own display
        // side does.
        const fmrb_link_graphics_image_created_t none = {};
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
        socket_server_send_ack(msg_type, seq, (const uint8_t *)&none, sizeof(none));
#else
        COMM_INTERFACE->send_ack(msg_type, seq, (const uint8_t *)&none, sizeof(none));
#endif
        ret = 1;  // ACK already sent
    }
    // After the command: see PP_DRAWS_ON.
    if (pp_state->drawing == PP_SCREEN) pp_state->screen_touched = true;
    else if (pp_state->drawing != 0 && pp_state->drawing == pp_state->bg_id) pp_state->bg_touched = true;
    pp_state->drawing = 0;
    return ret;
}

extern "C" void graphics_handler_set_partial_present(bool on) {
    if (pp_state) pp_state->want = on;   // followed by the next frame
}

static int process_command(uint8_t msg_type, uint8_t cmd_type, uint8_t seq, const uint8_t *data, size_t size) {
    if (!g_lgfx) {
        return -1;
    }

    // msg_type: message type (for ACK response)
    // cmd_type: graphics command type (from msgpack sub_cmd field)
    // data: structure data only (no cmd_type prefix)

    switch (cmd_type) {
        case FMRB_LINK_GFX_CLEAR:
        case FMRB_LINK_GFX_FILL_SCREEN:
            if (size >= sizeof(fmrb_link_graphics_clear_t)) {
                const fmrb_link_graphics_clear_t *cmd = (const fmrb_link_graphics_clear_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->fillScreen(cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_PIXEL:
            if (size >= sizeof(fmrb_link_graphics_pixel_t)) {
                const fmrb_link_graphics_pixel_t *cmd = (const fmrb_link_graphics_pixel_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->drawPixel(cmd->x, cmd->y, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_LINE:
            if (size >= sizeof(fmrb_link_graphics_line_t)) {
                const fmrb_link_graphics_line_t *cmd = (const fmrb_link_graphics_line_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->drawLine(cmd->x1, cmd->y1, cmd->x2, cmd->y2, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_LINES:
            // Every line as DRAW_LINE draws it, in one write transaction.
            if (size >= sizeof(fmrb_link_graphics_lines_t)) {
                const fmrb_link_graphics_lines_t *cmd = (const fmrb_link_graphics_lines_t*)data;
                if (size < fmrb_link_graphics_lines_size(cmd)) break;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                const uint8_t *xy = data + sizeof(*cmd);
                const uint8_t *cols = xy + (size_t)cmd->count * 8;
                target->startWrite();
                for (int i = 0; i < cmd->count; i++) {
                    const size_t k = 4 * (size_t)i;
                    target->drawLine(fmrb_link_graphics_lines_coord(xy, k), fmrb_link_graphics_lines_coord(xy, k + 1),
                                     fmrb_link_graphics_lines_coord(xy, k + 2), fmrb_link_graphics_lines_coord(xy, k + 3),
                                     (uint8_t)(cmd->per_line ? cols[i] : cmd->color));  // RGB332, as DRAW_LINE's
                }
                target->endWrite();
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_RECT:
            if (size >= sizeof(fmrb_link_graphics_rect_t)) {
                const fmrb_link_graphics_rect_t *cmd = (const fmrb_link_graphics_rect_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->drawRect(cmd->x, cmd->y, cmd->width, cmd->height, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_FILL_RECT:
            if (size >= sizeof(fmrb_link_graphics_rect_t)) {
                const fmrb_link_graphics_rect_t *cmd = (const fmrb_link_graphics_rect_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->fillRect(cmd->x, cmd->y, cmd->width, cmd->height, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_BLEND_RECT:
            if (size >= sizeof(fmrb_link_graphics_blend_rect_t)) {
                const fmrb_link_graphics_blend_rect_t *cmd = (const fmrb_link_graphics_blend_rect_t*)data;
                LovyanGFX* blend_target = resolve_draw_target(cmd->canvas_id);
                if (!blend_target) return -1;
                LGFX_Sprite* sprite = static_cast<LGFX_Sprite*>(blend_target);
                // The canvas holds RGB332 bytes: read the raw byte
                // (readPixelValue; readPixel converts to RGB565) and write a
                // uint8_t (drawPixel takes an int as RGB565/888). Clipped to
                // the canvas, since readPixelValue does not check bounds.
                int32_t x0 = cmd->x < 0 ? 0 : cmd->x;
                int32_t y0 = cmd->y < 0 ? 0 : cmd->y;
                int32_t x_end = (int32_t)cmd->x + cmd->width;
                int32_t y_end = (int32_t)cmd->y + cmd->height;
                if (x_end > sprite->width()) x_end = sprite->width();
                if (y_end > sprite->height()) y_end = sprite->height();
                if (cmd->mode == FMRB_BLEND_MODE_XOR) {
                    for (int32_t py = y0; py < y_end; py++) {
                        for (int32_t px = x0; px < x_end; px++) {
                            uint8_t pixel = (uint8_t)sprite->readPixelValue(px, py);
                            sprite->drawPixel(px, py, (uint8_t)(pixel ^ cmd->color));
                        }
                    }
                } else {
                    // FMRB_BLEND_MODE_ADD (default)
                    uint8_t add_r = (cmd->color >> 5) & 0x07;
                    uint8_t add_g = (cmd->color >> 2) & 0x07;
                    uint8_t add_b = cmd->color & 0x03;
                    for (int32_t py = y0; py < y_end; py++) {
                        for (int32_t px = x0; px < x_end; px++) {
                            uint8_t pixel = (uint8_t)sprite->readPixelValue(px, py);
                            uint8_t r = (pixel >> 5) & 0x07;
                            uint8_t g = (pixel >> 2) & 0x07;
                            uint8_t b = pixel & 0x03;
                            r = (r + add_r > 7) ? 7 : r + add_r;
                            g = (g + add_g > 7) ? 7 : g + add_g;
                            b = (b + add_b > 3) ? 3 : b + add_b;
                            sprite->drawPixel(px, py, (uint8_t)((r << 5) | (g << 2) | b));
                        }
                    }
                }
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_ROUND_RECT:
            if (size >= sizeof(fmrb_link_graphics_round_rect_t)) {
                const fmrb_link_graphics_round_rect_t *cmd = (const fmrb_link_graphics_round_rect_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->drawRoundRect(cmd->x, cmd->y, cmd->width, cmd->height, cmd->radius, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_FILL_ROUND_RECT:
            if (size >= sizeof(fmrb_link_graphics_round_rect_t)) {
                const fmrb_link_graphics_round_rect_t *cmd = (const fmrb_link_graphics_round_rect_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->fillRoundRect(cmd->x, cmd->y, cmd->width, cmd->height, cmd->radius, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_CIRCLE:
            if (size >= sizeof(fmrb_link_graphics_circle_t)) {
                const fmrb_link_graphics_circle_t *cmd = (const fmrb_link_graphics_circle_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->drawCircle(cmd->x, cmd->y, cmd->radius, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_FILL_CIRCLE:
            if (size >= sizeof(fmrb_link_graphics_circle_t)) {
                const fmrb_link_graphics_circle_t *cmd = (const fmrb_link_graphics_circle_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->fillCircle(cmd->x, cmd->y, cmd->radius, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_ELLIPSE:
            if (size >= sizeof(fmrb_link_graphics_ellipse_t)) {
                const fmrb_link_graphics_ellipse_t *cmd = (const fmrb_link_graphics_ellipse_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->drawEllipse(cmd->x, cmd->y, cmd->rx, cmd->ry, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_FILL_ELLIPSE:
            if (size >= sizeof(fmrb_link_graphics_ellipse_t)) {
                const fmrb_link_graphics_ellipse_t *cmd = (const fmrb_link_graphics_ellipse_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->fillEllipse(cmd->x, cmd->y, cmd->rx, cmd->ry, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_TRIANGLE:
            if (size >= sizeof(fmrb_link_graphics_triangle_t)) {
                const fmrb_link_graphics_triangle_t *cmd = (const fmrb_link_graphics_triangle_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->drawTriangle(cmd->x0, cmd->y0, cmd->x1, cmd->y1, cmd->x2, cmd->y2, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_FILL_TRIANGLE:
            if (size >= sizeof(fmrb_link_graphics_triangle_t)) {
                const fmrb_link_graphics_triangle_t *cmd = (const fmrb_link_graphics_triangle_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->fillTriangle(cmd->x0, cmd->y0, cmd->x1, cmd->y1, cmd->x2, cmd->y2, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_FILL_TRIANGLES:
            // Every triangle as FILL_TRIANGLE fills it, in one write transaction.
            if (size >= sizeof(fmrb_link_graphics_triangles_t)) {
                const fmrb_link_graphics_triangles_t *cmd = (const fmrb_link_graphics_triangles_t*)data;
                if (size < fmrb_link_graphics_triangles_size(cmd)) break;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                const uint8_t *xy = data + sizeof(*cmd);
                const uint8_t *cols = xy + (size_t)cmd->count * 12;
                target->startWrite();
                for (int i = 0; i < cmd->count; i++) {
                    int16_t t[6];
                    for (int j = 0; j < 6; j++) t[j] = fmrb_link_graphics_lines_coord(xy, 6 * (size_t)i + j);
                    target->fillTriangle(t[0], t[1], t[2], t[3], t[4], t[5],
                                         (uint8_t)(cmd->per_tri ? cols[i] : cmd->color));  // RGB332, as FILL_TRIANGLE's
                }
                target->endWrite();
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_ARC:
            if (size >= sizeof(fmrb_link_graphics_arc_t)) {
                const fmrb_link_graphics_arc_t *cmd = (const fmrb_link_graphics_arc_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->drawArc(cmd->x, cmd->y, cmd->r1, cmd->r0, (float)cmd->angle0, (float)cmd->angle1, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_FILL_ARC:
            if (size >= sizeof(fmrb_link_graphics_arc_t)) {
                const fmrb_link_graphics_arc_t *cmd = (const fmrb_link_graphics_arc_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->fillArc(cmd->x, cmd->y, cmd->r1, cmd->r0, (float)cmd->angle0, (float)cmd->angle1, cmd->color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_SET_TEXT_SIZE:
            if (size >= sizeof(fmrb_link_graphics_text_size_t)) {
                const fmrb_link_graphics_text_size_t *cmd = (const fmrb_link_graphics_text_size_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                target->setTextSize((float)cmd->size);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_SET_FONT:
            if (size >= sizeof(fmrb_link_graphics_set_font_t)) {
                const fmrb_link_graphics_set_font_t *cmd = (const fmrb_link_graphics_set_font_t*)data;
                LovyanGFX* target = resolve_draw_target(cmd->canvas_id);
                if (!target) return -1;
                switch (cmd->family) {
                    case FMRB_LINK_GFX_FONT_FAMILY_DEFAULT:
                        target->setFont(&lgfx::fonts::Font0);
                        break;
                    case FMRB_LINK_GFX_FONT_FAMILY_JA:
                        // size=8 -> misaki (matches the system 8px UI height),
                        // 10, 12 and 16 -> efontJA (readability over
                        // compactness). A size this build does not carry
                        // lands on 12.
                        if (cmd->size == 8) {
                            target->setFont(&lgfx::fonts::misaki_8);
                        } else if (cmd->size == 16 && FMRB_FONT_JA_EXTRA) {
                            target->setFont(&lgfx::fonts::efontJA_16);
                        } else if (cmd->size == 10 && FMRB_FONT_JA_EXTRA) {
                            target->setFont(&lgfx::fonts::efontJA_10);
                        } else {
                            if (cmd->size != 12) {
                                ESP_LOGW(TAG, "SET_FONT: no JA %upx, using 12",
                                         cmd->size);
                            }
                            target->setFont(&lgfx::fonts::efontJA_12);
                        }
                        break;
                    case FMRB_LINK_GFX_FONT_FAMILY_JA_BOLD:
                        // The bold cut is one more font in flash, which the
                        // WROVER's 2000K app partition may not have to spare
                        // (doc/picorabbit/report/p6.md has the numbers). Where
                        // it is missing, the regular cut is drawn and the
                        // caller, told by FmrbGfx#set_font what it got, draws
                        // its own bold instead.
                        if (FMRB_FONT_JA_EXTRA) {
                            if (cmd->size != 12) {
                                ESP_LOGW(TAG, "SET_FONT: no JA bold %upx, using 12",
                                         cmd->size);
                            }
                            target->setFont(&lgfx::fonts::efontJA_12_b);
                        } else {
                            target->setFont(&lgfx::fonts::efontJA_12);
                        }
                        break;
                    default:
                        ESP_LOGW(TAG, "SET_FONT: unknown family=%u", cmd->family);
                        return -1;
                }
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_STRING:
            // Use structure from fmrb_link_protocol.h (no cmd_type in data)
            if (size < sizeof(fmrb_link_graphics_text_t)) {
                ESP_LOGE(TAG, "String command too small: size=%zu, expected>=%zu", size, sizeof(fmrb_link_graphics_text_t));
                break;
            }
            {
                const fmrb_link_graphics_text_t *text_cmd = (const fmrb_link_graphics_text_t*)data;

                size_t expected_size = sizeof(fmrb_link_graphics_text_t) + text_cmd->text_len;
                if (size < expected_size) {
                    ESP_LOGE(TAG, "String command size mismatch: expected=%zu, actual=%zu, text_len=%u",
                            expected_size, size, text_cmd->text_len);
                    break;
                }

                // Text data follows the structure
                const char *text_data = (const char*)(data + sizeof(fmrb_link_graphics_text_t));
                char text_buf[256];
                size_t len = text_cmd->text_len < 255 ? text_cmd->text_len : 255;
                memcpy(text_buf, text_data, len);
                text_buf[len] = '\0';

                ESP_LOGD(TAG, "DRAW_STRING: canvas_id=%u, x=%d, y=%d, color=0x%02x, bg_color=0x%02x, bg_transparent=%d, text='%s'",
                       text_cmd->canvas_id, (int)text_cmd->x, (int)text_cmd->y, text_cmd->color,
                       text_cmd->bg_color, text_cmd->bg_transparent, text_buf);

                // Get target from command (with sprite override)
                LovyanGFX* target = resolve_draw_target(text_cmd->canvas_id);
                if (!target) return -1;

                // Set text color with optional background
                if (text_cmd->bg_transparent) {
                    // Foreground only (transparent background)
                    target->setTextColor(text_cmd->color);
                } else {
                    // Foreground and background color
                    target->setTextColor(text_cmd->color, text_cmd->bg_color);
                }

                target->setCursor(text_cmd->x, text_cmd->y);

                if (text_cmd->hybrid_mode == 1) {
                    // Hybrid mode: render ASCII runs with Font0 and UTF-8
                    // multi-byte runs with misaki_8. LovyanGFX print() keeps the
                    // cursor between calls so runs stitch together naturally.
                    const lgfx::IFont* saved_font = target->getFont();
                    const uint8_t* p = (const uint8_t*)text_buf;
                    const uint8_t* end = p + len;
                    char run_buf[256];
                    while (p < end) {
                        const uint8_t* run_start = p;
                        bool is_ascii = (*p < 0x80);
                        if (is_ascii) {
                            while (p < end && *p < 0x80) p++;
                            target->setFont(&lgfx::fonts::Font0);
                        } else {
                            while (p < end && *p >= 0x80) p++;
                            target->setFont(&lgfx::fonts::misaki_8);
                        }
                        size_t run_len = p - run_start;
                        if (run_len >= sizeof(run_buf)) run_len = sizeof(run_buf) - 1;
                        memcpy(run_buf, run_start, run_len);
                        run_buf[run_len] = '\0';
                        target->print(run_buf);
                    }
                    // Restore the caller's font selection so subsequent draws
                    // (and the Ruby-side @current_font cache) stay consistent.
                    target->setFont(saved_font);
                } else {
                    target->print(text_buf);
                }
                ESP_LOGD(TAG, "DRAW_STRING: Text drawn");
                return 0;
            }

        // case FMRB_LINK_GFX_PRESENT:
        //     if (size >= sizeof(fmrb_link_graphics_present_t)) {
        //         const fmrb_link_graphics_present_t *cmd = (const fmrb_link_graphics_present_t*)data;
        //         ESP_LOGD(TAG, "PRESENT: canvas_id=%u", cmd->canvas_id);

        //         if (cmd->canvas_id == FMRB_CANVAS_SCREEN) {
        //             // Direct screen update - nothing to do, main loop handles rendering
        //             ESP_LOGD(TAG, "PRESENT: Screen - will be rendered in main loop");
        //         } else {
        //             // Push draw_buffer to render_buffer for the specified canvas
        //             canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
        //             if (!canvas) {
        //                 ESP_LOGE(TAG, "Canvas %u not found for present", cmd->canvas_id);
        //                 return -1;
        //             }

        //             // Copy draw_buffer to render_buffer (double buffering)
        //             ESP_LOGD(TAG, "PRESENT: Copying draw_buffer to render_buffer for canvas %u", cmd->canvas_id);
        //             canvas->draw_buffer->pushSprite(canvas->render_buffer, 0, 0);
        //             canvas->dirty = true;
        //         }

        //         // Note: Rendering and display() are handled by main loop at ~60fps
        //         ESP_LOGD(TAG, "PRESENT: Canvas updated, will be rendered in main loop");
        //         return 0;
        //     }
        //     break;

        // Canvas management commands
        case FMRB_LINK_GFX_CREATE_CANVAS:
            if (size >= sizeof(fmrb_link_graphics_create_canvas_t)) {
                const fmrb_link_graphics_create_canvas_t *cmd = (const fmrb_link_graphics_create_canvas_t*)data;

                // Allocate new canvas ID (ignore cmd->canvas_id from client)
                uint16_t canvas_id = take_free_id(&g_next_canvas_id, [](uint16_t i) {
                    return i == 0xFFFF /* FMRB_CANVAS_INVALID */ ||
                           canvas_state_find(i) != nullptr;
                });

                // Allocate canvas state (z_order and transparency settings applied
                // before the canvas becomes visible to the render task)
                canvas_state_t* canvas = canvas_state_alloc(canvas_id, cmd->width, cmd->height,
                                                            cmd->z_order,
                                                            cmd->use_transparent != 0,
                                                            cmd->transparent_color);
                if (!canvas) {
                    ESP_LOGE(TAG, "Failed to allocate canvas %u (%dx%d)",
                            canvas_id, (int)cmd->width, (int)cmd->height);
                    return -1;
                }

                ESP_LOGI(TAG, "Canvas created: ID=%u, %dx%d, z_order=%d", canvas_id, (int)cmd->width, (int)cmd->height, (int)cmd->z_order);

                // Send ACK with canvas_id
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
                socket_server_send_ack(msg_type, seq, (const uint8_t*)&canvas_id, sizeof(canvas_id));
#else
                COMM_INTERFACE->send_ack(msg_type, seq, (const uint8_t*)&canvas_id, sizeof(canvas_id));
#endif
                return 1;  // ACK already sent with canvas_id
            }
            break;

        case FMRB_LINK_GFX_DELETE_CANVAS:
            if (size >= sizeof(fmrb_link_graphics_delete_canvas_t)) {
                const fmrb_link_graphics_delete_canvas_t *cmd = (const fmrb_link_graphics_delete_canvas_t*)data;

                canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
                if (!canvas) {
                    ESP_LOGE(TAG, "Canvas %u not found", cmd->canvas_id);
                    return -1;
                }

                // If deleting current target, switch back to screen
                if (g_current_target == cmd->canvas_id) {
                    g_current_target = FMRB_CANVAS_SCREEN;
                }

                // Auto-cleanup all sprites belonging to this canvas
                sprite_manager_delete_all_for_canvas(cmd->canvas_id);

                // Auto-cleanup all 1bpp masks belonging to this canvas
                int mask_freed = mask_store_free_for_canvas(cmd->canvas_id);
                if (mask_freed > 0) {
                    ESP_LOGI(TAG, "Auto-freed %d masks for canvas %u",
                             mask_freed, cmd->canvas_id);
                }

                // Auto-cleanup all GfxBlock programs belonging to this canvas
                gfx_vm_delete_progs_by_canvas(cmd->canvas_id);

#if defined(CONFIG_IDF_TARGET_LINUX)
                // The owner of the alternate screen ends: the screen
                // goes back by itself (the kernel's request may come later).
                xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
                screen_mode_owner_leaving(cmd->canvas_id, "owner deleted");
                xSemaphoreGive(g_canvas_mutex);
#endif
                canvas_state_free(canvas);
                ESP_LOGI(TAG, "Canvas deleted: ID=%u", cmd->canvas_id);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_SET_WINDOW_ORDER:
            if (size >= sizeof(fmrb_link_graphics_set_window_order_t)) {
                const fmrb_link_graphics_set_window_order_t *cmd = (const fmrb_link_graphics_set_window_order_t*)data;

                // Hold the mutex across find + update so the render task's
                // qsort cannot swap canvas array entries between locating the
                // target canvas and writing its new z_order, which would
                // otherwise corrupt a different canvas's z_order permanently.
                xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
                canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
                if (!canvas) {
                    xSemaphoreGive(g_canvas_mutex);
                    ESP_LOGE(TAG, "Canvas %u not found for SET_WINDOW_ORDER", cmd->canvas_id);
                    return -1;
                }
                canvas->z_order = cmd->z_order;
                xSemaphoreGive(g_canvas_mutex);
                ESP_LOGI(TAG, "Canvas %u z_order updated to %d", cmd->canvas_id, cmd->z_order);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_SET_CANVAS_VISIBLE:
            if (size >= sizeof(fmrb_link_graphics_set_canvas_visible_t)) {
                const fmrb_link_graphics_set_canvas_visible_t *cmd = (const fmrb_link_graphics_set_canvas_visible_t*)data;

                canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
                if (!canvas) {
                    ESP_LOGE(TAG, "Canvas %u not found for SET_CANVAS_VISIBLE", cmd->canvas_id);
                    return -1;
                }

                xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
                canvas->is_visible = (cmd->visible != 0);
#if defined(CONFIG_IDF_TARGET_LINUX)
                if (!canvas->is_visible) screen_mode_owner_leaving(cmd->canvas_id, "owner hidden");
#endif
                xSemaphoreGive(g_canvas_mutex);
                ESP_LOGI(TAG, "Canvas %u visibility set to %d", cmd->canvas_id, cmd->visible);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_GET_PIXEL:
            if (size >= sizeof(fmrb_link_graphics_get_pixel_t)) {
                const fmrb_link_graphics_get_pixel_t *cmd = (const fmrb_link_graphics_get_pixel_t*)data;
                fmrb_link_graphics_pixel_value_t resp = { .color = 0, .status = 0xFF };

                // Use readPixelValue on the sprite to get the raw RGB332 byte.
                // readPixel goes through the base LovyanGFX color-conversion
                // path and would return RGB565 here, whose low byte does not
                // match the stored RGB332 value.
                LGFX_Sprite* sprite_target = nullptr;
                int32_t w = 0, h = 0;
                if (cmd->canvas_id == FMRB_CANVAS_SCREEN) {
                    // Screen readback is not supported for now — would need
                    // a different path because g_lgfx is not an LGFX_Sprite.
                    resp.status = 0xFF;
                } else {
                    canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
                    if (canvas && canvas->draw_buffer) {
                        sprite_target = canvas->draw_buffer;
                        w = canvas->active_width;
                        h = canvas->active_height;
                    }
                }

                if (!sprite_target && cmd->canvas_id != FMRB_CANVAS_SCREEN) {
                    ESP_LOGW(TAG, "GET_PIXEL: canvas %u not found", cmd->canvas_id);
                    resp.status = 0xFF;
                } else if (sprite_target) {
                    if (cmd->x < 0 || cmd->y < 0 || cmd->x >= w || cmd->y >= h) {
                        resp.status = 1;   // out of range
                    } else {
                        resp.color = (uint8_t)sprite_target->readPixelValue(cmd->x, cmd->y);
                        resp.status = 0;
                    }
                }

#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
                socket_server_send_ack(msg_type, seq, (const uint8_t*)&resp, sizeof(resp));
#else
                COMM_INTERFACE->send_ack(msg_type, seq, (const uint8_t*)&resp, sizeof(resp));
#endif
                return 1;  // ACK already sent
            }
            break;

        case FMRB_LINK_GFX_SET_COMPOSITE_REGIONS: {
            // Variable-length payload: 4-byte header + count * 14-byte region.
            const size_t header_size = offsetof(fmrb_link_graphics_set_composite_regions_t, regions);
            if (size < header_size) {
                ESP_LOGE(TAG, "SET_COMPOSITE_REGIONS: payload too small (%zu)", size);
                return -1;
            }
            const fmrb_link_graphics_set_composite_regions_t *cmd =
                (const fmrb_link_graphics_set_composite_regions_t*)data;

            uint8_t count = cmd->count;
            if (count > FMRB_LINK_MAX_COMPOSITE_REGIONS) {
                ESP_LOGW(TAG, "SET_COMPOSITE_REGIONS: count %u exceeds max %u, clipping",
                         count, (unsigned)FMRB_LINK_MAX_COMPOSITE_REGIONS);
                count = FMRB_LINK_MAX_COMPOSITE_REGIONS;
            }
            size_t expected = header_size + (size_t)count * sizeof(fmrb_link_graphics_composite_region_t);
            if (size < expected) {
                ESP_LOGE(TAG, "SET_COMPOSITE_REGIONS: payload %zu < expected %zu (count=%u)",
                         size, expected, count);
                return -1;
            }

            canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
            if (!canvas) {
                ESP_LOGE(TAG, "Canvas %u not found for SET_COMPOSITE_REGIONS", cmd->canvas_id);
                return -1;
            }

            xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
            if (count > 0) {
                memcpy(canvas->regions, cmd->regions,
                       (size_t)count * sizeof(fmrb_link_graphics_composite_region_t));
            }
            canvas->region_count = count;
            xSemaphoreGive(g_canvas_mutex);
            ESP_LOGI(TAG, "Canvas %u composite regions set: count=%u", cmd->canvas_id, count);
            return 0;
        }

        case FMRB_LINK_GFX_SET_SPRITE_CLIP: {
            if (size < sizeof(fmrb_link_graphics_set_sprite_clip_t)) {
                ESP_LOGE(TAG, "SET_SPRITE_CLIP: payload too small (%zu)", size);
                return -1;
            }
            const fmrb_link_graphics_set_sprite_clip_t *cmd =
                (const fmrb_link_graphics_set_sprite_clip_t*)data;

            canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
            if (!canvas) {
                ESP_LOGE(TAG, "Canvas %u not found for SET_SPRITE_CLIP", cmd->canvas_id);
                return -1;
            }

            xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
            if (cmd->w == 0 || cmd->h == 0 ||
                cmd->x >= canvas->active_width || cmd->y >= canvas->active_height) {
                canvas->clip_x = canvas->clip_y = 0;
                canvas->clip_w = canvas->clip_h = 0;
            } else {
                uint16_t max_w = canvas->active_width - cmd->x;
                uint16_t max_h = canvas->active_height - cmd->y;
                canvas->clip_x = cmd->x;
                canvas->clip_y = cmd->y;
                canvas->clip_w = (cmd->w < max_w) ? cmd->w : max_w;
                canvas->clip_h = (cmd->h < max_h) ? cmd->h : max_h;
            }
#if defined(CONFIG_IDF_TARGET_LINUX)
            // FmrbApp re-sends the clip from its resize handler: from here on
            // the owner's presents are laid out for its new size.
            if (canvas->canvas_id == s_smode.owner && s_smode.owner_resize_unacked) {
                s_smode.owner_resize_unacked = false;
                ESP_LOGI(TAG, "screen mode: owner %u handled its resize", canvas->canvas_id);
            }
#endif
            xSemaphoreGive(g_canvas_mutex);
            ESP_LOGI(TAG, "Canvas %u sprite clip set: (%u,%u) %ux%u",
                     cmd->canvas_id, canvas->clip_x, canvas->clip_y,
                     canvas->clip_w, canvas->clip_h);
            return 0;
        }

        case FMRB_LINK_GFX_CREATE_MASK: {
            // BEGIN: reserve a zero-filled mask buffer of size width*height
            // bits. Data is streamed in subsequently via MASK_DATA chunks.
            fmrb_link_graphics_mask_created_t resp = { .mask_id = 0 };

            do {
                if (size < sizeof(fmrb_link_graphics_create_mask_t)) {
                    ESP_LOGE(TAG, "CREATE_MASK: payload too small (%zu)", size);
                    break;
                }
                const fmrb_link_graphics_create_mask_t *cmd =
                    (const fmrb_link_graphics_create_mask_t *)data;
                if (cmd->width == 0 || cmd->height == 0) {
                    ESP_LOGE(TAG, "CREATE_MASK: invalid dimensions %ux%u",
                             cmd->width, cmd->height);
                    break;
                }
                uint32_t row_bytes = (uint32_t)((cmd->width + 7) / 8);
                uint32_t mask_bytes = row_bytes * cmd->height;
                int slot = -1;
                for (int i = 0; i < MAX_MASK_STORE; i++) {
                    if (!g_mask_store[i].in_use) { slot = i; break; }
                }
                if (slot < 0) {
                    ESP_LOGE(TAG, "CREATE_MASK: mask store full");
                    break;
                }
                uint8_t *buf;
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
                buf = (uint8_t *)calloc(1, mask_bytes);
#else
                buf = (uint8_t *)heap_caps_calloc(1, mask_bytes, MALLOC_CAP_SPIRAM);
#endif
                if (!buf) {
                    ESP_LOGE(TAG, "CREATE_MASK: alloc failed (%u bytes)", (unsigned)mask_bytes);
                    break;
                }
                uint16_t new_id = take_free_id(&g_next_mask_id, [](uint16_t i) {
                    return mask_store_find(i) != nullptr;
                });
                g_mask_store[slot].in_use = true;
                g_mask_store[slot].mask_id = new_id;
                g_mask_store[slot].canvas_id = cmd->canvas_id;
                g_mask_store[slot].width = cmd->width;
                g_mask_store[slot].height = cmd->height;
                g_mask_store[slot].data = buf;
                resp.mask_id = new_id;
                ESP_LOGD(TAG, "CREATE_MASK: id=%u canvas=%u reserved %ux%u (%u bytes)",
                         new_id, cmd->canvas_id,
                         cmd->width, cmd->height, (unsigned)mask_bytes);
            } while (0);

#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
            socket_server_send_ack(msg_type, seq, (const uint8_t*)&resp, sizeof(resp));
#else
            COMM_INTERFACE->send_ack(msg_type, seq, (const uint8_t*)&resp, sizeof(resp));
#endif
            return 1;
        }

        case FMRB_LINK_GFX_MASK_DATA:
            if (size >= sizeof(fmrb_link_graphics_mask_data_t)) {
                const fmrb_link_graphics_mask_data_t *cmd =
                    (const fmrb_link_graphics_mask_data_t *)data;
                if (sizeof(*cmd) + cmd->chunk_len > size) {
                    ESP_LOGE(TAG, "MASK_DATA: chunk_len %u extends past payload (%zu)",
                             cmd->chunk_len, size);
                    return -1;
                }
                mask_store_entry_t *m = mask_store_find(cmd->mask_id);
                if (!m) {
                    ESP_LOGE(TAG, "MASK_DATA: mask %u not found", cmd->mask_id);
                    return -1;
                }
                uint32_t total = (uint32_t)((m->width + 7) / 8) * m->height;
                if ((uint64_t)cmd->offset + cmd->chunk_len > total) {
                    ESP_LOGE(TAG, "MASK_DATA: chunk %u..%u exceeds mask size %u",
                             (unsigned)cmd->offset,
                             (unsigned)(cmd->offset + cmd->chunk_len),
                             (unsigned)total);
                    return -1;
                }
                memcpy(m->data + cmd->offset, data + sizeof(*cmd), cmd->chunk_len);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DELETE_MASK:
            if (size >= sizeof(fmrb_link_graphics_delete_mask_t)) {
                const fmrb_link_graphics_delete_mask_t *cmd =
                    (const fmrb_link_graphics_delete_mask_t *)data;
                mask_store_entry_t *m = mask_store_find(cmd->mask_id);
                if (m) {
                    mask_store_free_entry(m);
                    ESP_LOGD(TAG, "DELETE_MASK: id=%u", cmd->mask_id);
                } else {
                    ESP_LOGW(TAG, "DELETE_MASK: id=%u not found", cmd->mask_id);
                }
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_IMAGE_MASKED:
            if (size >= sizeof(fmrb_link_graphics_draw_image_masked_t)) {
                const fmrb_link_graphics_draw_image_masked_t *cmd =
                    (const fmrb_link_graphics_draw_image_masked_t *)data;

                LGFX_Sprite *src = (LGFX_Sprite *)sprite_manager_get_image_sprite(cmd->image_id);
                if (!src) {
                    ESP_LOGE(TAG, "DRAW_IMAGE_MASKED: image %u not found", cmd->image_id);
                    return -1;
                }
                mask_store_entry_t *mask = mask_store_find(cmd->mask_id);
                if (!mask) {
                    ESP_LOGE(TAG, "DRAW_IMAGE_MASKED: mask %u not found", cmd->mask_id);
                    return -1;
                }
                LGFX_Sprite *dst = nullptr;
                if (cmd->canvas_id == FMRB_CANVAS_SCREEN) {
                    ESP_LOGE(TAG, "DRAW_IMAGE_MASKED: screen target not supported");
                    return -1;
                } else {
                    canvas_state_t *canvas = canvas_state_find(cmd->canvas_id);
                    if (!canvas || !canvas->draw_buffer) {
                        ESP_LOGE(TAG, "DRAW_IMAGE_MASKED: canvas %u not found", cmd->canvas_id);
                        return -1;
                    }
                    dst = canvas->draw_buffer;
                    canvas->dirty = true;
                    PP_DRAWS_ON(cmd->canvas_id);
                }

                int mw = mask->width;
                int mh = mask->height;
                int sw = src->width();
                int sh = src->height();
                int row_bytes = (mw + 7) / 8;
                const uint8_t *mdata = mask->data;

                for (int yy = 0; yy < mh; yy++) {
                    // Skip rows entirely outside the source sprite.
                    if (yy >= sh) break;
                    const uint8_t *row = mdata + yy * row_bytes;
                    for (int xx = 0; xx < mw; xx++) {
                        if (xx >= sw) break;
                        uint8_t bit = (row[xx >> 3] >> (7 - (xx & 7))) & 1;
                        if (!bit) continue;
                        uint8_t pixel = (uint8_t)src->readPixelValue(xx, yy);
                        dst->drawPixel(cmd->x + xx, cmd->y + yy, pixel);
                    }
                }
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_TILE:
            if (size >= sizeof(fmrb_link_graphics_draw_tile_t)) {
                const fmrb_link_graphics_draw_tile_t *cmd =
                    (const fmrb_link_graphics_draw_tile_t *)data;

                LGFX_Sprite *src = (LGFX_Sprite *)sprite_manager_get_image_sprite(cmd->image_id);
                if (!src) {
                    ESP_LOGE(TAG, "DRAW_TILE: image %u not found", cmd->image_id);
                    return -1;
                }
                LGFX_Sprite *dst = resolve_tile_target(cmd->canvas_id);
                if (!dst) return -1;

                uint8_t transparent_color = 0;
                bool has_transparent =
                    sprite_manager_get_image_transparent(cmd->image_id,
                                                         &transparent_color) == 1;

                const fmrb_tile_span_t t = {cmd->src_x, cmd->src_y, cmd->dst_x, cmd->dst_y,
                                            cmd->w, cmd->h};
                fmrb_tile_copy_8((const uint8_t *)src->getBuffer(), src->width(), src->height(),
                                 (uint8_t *)dst->getBuffer(), dst->width(), dst->height(),
                                 t, has_transparent, transparent_color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_DRAW_TILE_SCALED:
            if (size >= sizeof(fmrb_link_graphics_draw_tile_scaled_t)) {
                const fmrb_link_graphics_draw_tile_scaled_t *cmd =
                    (const fmrb_link_graphics_draw_tile_scaled_t *)data;

                LGFX_Sprite *src = (LGFX_Sprite *)sprite_manager_get_image_sprite(cmd->image_id);
                if (!src) {
                    ESP_LOGE(TAG, "DRAW_TILE_SCALED: image %u not found", cmd->image_id);
                    return -1;
                }
                LGFX_Sprite *dst = resolve_tile_target(cmd->canvas_id);
                if (!dst) return -1;

                uint8_t transparent_color = 0;
                bool has_transparent =
                    sprite_manager_get_image_transparent(cmd->image_id,
                                                         &transparent_color) == 1;
                draw_tile_scaled(src, dst, cmd, has_transparent, transparent_color);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_UPDATE_WINDOW:
            if (size >= sizeof(fmrb_link_graphics_update_window_t)) {
                const fmrb_link_graphics_update_window_t *cmd = (const fmrb_link_graphics_update_window_t*)data;

                canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
                if (!canvas) {
                    ESP_LOGE(TAG, "Canvas %u not found for UPDATE_WINDOW", cmd->canvas_id);
                    return -1;
                }

                ESP_LOGI(TAG, "UPDATE_WINDOW: canvas_id=%u, pos=(%d,%d), active_size=%dx%d",
                          cmd->canvas_id, (int)cmd->x, (int)cmd->y, (int)cmd->width, (int)cmd->height);

                // Lock to prevent render_frame from reading inconsistent state
                xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);

                // Update position
                canvas->push_x = cmd->x;
                canvas->push_y = cmd->y;

                // Update active size by calling setBuffer with new dimensions
                // This reuses the same external memory buffer with new width/height
#if defined(CONFIG_IDF_TARGET_LINUX)
                {
                    // A size past the allocation would draw past the buffer.
                    uint16_t nw = (uint16_t)cmd->width;
                    uint16_t nh = (uint16_t)cmd->height;
                    if (nw > canvas->width || nh > canvas->height) {
                        ESP_LOGW(TAG, "UPDATE_WINDOW: canvas %u %ux%u is larger than its buffer (%ux%u), cut down",
                                 cmd->canvas_id, nw, nh, canvas->width, canvas->height);
                        if (nw > canvas->width) nw = canvas->width;
                        if (nh > canvas->height) nh = canvas->height;
                    }
                    if (nw != canvas->active_width || nh != canvas->active_height) {
                        // The frame in the render buffer was laid out for the old size.
                        canvas->committed_fresh = false;
                        if (canvas->canvas_id == s_smode.owner) s_smode.owner_resize_unacked = true;
                    }
                    canvas->active_width = nw;
                    canvas->active_height = nh;
                }
#else
                canvas->active_width = (uint16_t)cmd->width;
                canvas->active_height = (uint16_t)cmd->height;
#endif
                // The buffers are read with a new row length from here on, and
                // a change noted before is in the old one.
                PP_DRAWS_ON(cmd->canvas_id);
                pp_note(cmd->canvas_id, 0, 0, canvas->active_width, canvas->active_height);

                // Reconfigure sprites with new dimensions (reusing same memory buffers)
                canvas->draw_buffer->setBuffer(canvas->draw_buffer_mem,
                                              canvas->active_width, canvas->active_height, 8);
                canvas->render_buffer->setBuffer(canvas->render_buffer_mem,
                                                canvas->active_width, canvas->active_height, 8);

                // Composite regions are sized for the old dimensions and may
                // now reach past the new buffer. Clear them so the next frame
                // falls back to full-area compositing; the consumer should
                // resend regions after resize if needed.
                canvas->region_count = 0;

                // Same for the sprite clip: it was sized for the old active
                // area. The app resends one for the new user area from its
                // resize handler.
                canvas->clip_x = canvas->clip_y = 0;
                canvas->clip_w = canvas->clip_h = 0;

                canvas->dirty = true;

                xSemaphoreGive(g_canvas_mutex);

                ESP_LOGI(TAG, "Canvas %u resized to %dx%d using setBuffer (allocated: %dx%d)",
                          cmd->canvas_id, canvas->active_width, canvas->active_height,
                          canvas->width, canvas->height);

                return 0;
            }
            break;

#if defined(CONFIG_IDF_TARGET_LINUX)
        case FMRB_LINK_GFX_SET_SCREEN_MODE:
            if (size >= sizeof(fmrb_link_graphics_set_screen_mode_t)) {
                const fmrb_link_graphics_set_screen_mode_t *cmd =
                    (const fmrb_link_graphics_set_screen_mode_t*)data;
                xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
                screen_mode_request(cmd->owner_canvas_id, cmd->width, cmd->height, cmd->flags);
                xSemaphoreGive(g_canvas_mutex);
                return 0;
            }
            break;
#endif

        case FMRB_LINK_GFX_SET_TARGET:
            if (size >= sizeof(fmrb_link_graphics_set_target_t)) {
                const fmrb_link_graphics_set_target_t *cmd = (const fmrb_link_graphics_set_target_t*)data;

                // Validate target
                if (cmd->target_id != FMRB_CANVAS_SCREEN) {
                    if (!canvas_state_find(cmd->target_id)) {
                        ESP_LOGE(TAG, "Canvas %u not found for set_target", cmd->target_id);
                        return -1;
                    }
                }

                g_current_target = cmd->target_id;
                ESP_LOGD(TAG, "Drawing target set: ID=%u %s", cmd->target_id,
                       cmd->target_id == FMRB_CANVAS_SCREEN ? "(screen)" : "(canvas)");
                return 0;
            }
            break;

        case FMRB_LINK_GFX_PUSH_CANVAS:
            if (size >= sizeof(fmrb_link_graphics_push_canvas_t)) {
                const fmrb_link_graphics_push_canvas_t *cmd = (const fmrb_link_graphics_push_canvas_t*)data;

                // Find source canvas
                canvas_state_t* src_canvas = canvas_state_find(cmd->canvas_id);
                if (!src_canvas) {
                    ESP_LOGE(TAG, "Canvas %u not found for push", cmd->canvas_id);
                    return -1;
                }

                // Determine destination (screen or canvas)
                LovyanGFX* dst;
                const char* dst_name;
                int push_x, push_y;

                if (cmd->dest_canvas_id == FMRB_CANVAS_RENDER) {
                    // Push to own render_buffer at (0,0), save position for later screen rendering
                    // Lock to prevent render_frame from reading while we update
                    PP_DRAWS_ON(src_canvas->canvas_id);
                    xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
                    dst = src_canvas->render_buffer;
                    dst_name = "render_canvas";
                    src_canvas->push_x = cmd->x;
                    src_canvas->push_y = cmd->y;
                    src_canvas->is_visible = true;  // Make visible on first present()
#if defined(CONFIG_IDF_TARGET_LINUX)
                    // The owner's frame counts only once it has handled its
                    // resize (owner_resize_unacked).
                    if (src_canvas->canvas_id != s_smode.owner || !s_smode.owner_resize_unacked) {
                        src_canvas->committed_fresh = true;
                    }
#endif
                    s_first_present_seen = true;
                    pp_state->present_count++;
                    push_x = 0;
                    push_y = 0;
                } else if(cmd->dest_canvas_id == 0) {
                    // Push directly to screen at specified position
                    dst = g_lgfx;
                    dst_name = "screen";
                    PP_DRAWS_ON(PP_SCREEN);
                    push_x = cmd->x;
                    push_y = cmd->y;
                } else {
                    ESP_LOGE(TAG, "Destination canvas %u is not supported yet...", cmd->dest_canvas_id);
                    // Store push position in canvas state (for render_frame)
                    // TODO: how to handle child canvas??
                    // src_canvas->push_x = cmd->x;
                    // src_canvas->push_y = cmd->y;
                    return -1;
                }


                // Push draw_buffer to destination
                LGFX_Sprite* src_sprite = src_canvas->draw_buffer;
                ESP_LOGD(TAG, "PUSH_CANVAS: src=%p (active=%dx%d), dst=%p (%s), push_at=(%d,%d), save_pos=(%d,%d)",
                       src_sprite, src_canvas->active_width, src_canvas->active_height, dst, dst_name,
                       push_x, push_y, (int)cmd->x, (int)cmd->y);

                // Since setBuffer configures sprite to active size, pushSprite transfers only active region
                const bool to_render = cmd->dest_canvas_id == FMRB_CANVAS_RENDER;
                const bool is_bg = to_render && pp_state->on && src_canvas->canvas_id == pp_state->bg_id;
                if (is_bg) {
                    // The next frame takes the background in (pp_render_frame).
                } else if (to_render && pp_state->on && !cmd->use_transparency) {
                    pp_commit(src_canvas->canvas_id,
                              (const uint8_t*)src_sprite->getBuffer(),
                              (uint8_t*)src_canvas->render_buffer->getBuffer(),
                              src_canvas->active_width, src_canvas->active_height);
                } else if (cmd->use_transparency) {
                    src_sprite->pushSprite(dst, push_x, push_y, cmd->transparent_color);
                    if (to_render) {
                        pp_note(src_canvas->canvas_id, 0, 0,
                                src_canvas->active_width, src_canvas->active_height);
                    }
                    ESP_LOGD(TAG, "Canvas pushed with transparency: ID=%u to %s at (%d,%d), transp=0x%02x",
                           cmd->canvas_id, dst_name, push_x, push_y, cmd->transparent_color);
                } else {
                    src_sprite->pushSprite(dst, push_x, push_y);
                    ESP_LOGD(TAG, "Canvas pushed: ID=%u to %s at (%d,%d)", cmd->canvas_id, dst_name, push_x, push_y);
                }

                // Composite sprites onto render buffer after draw_buffer copy.
                // The app-set clip (SET_SPRITE_CLIP) keeps them inside its
                // user area instead of over the frame it just drew. It is
                // applied here and dropped again because setBuffer() on resize
                // would silently reset a clip left on the sprite.
                // The background's are never shown.
                if (to_render && !is_bg && src_canvas->render_buffer) {
                    bool clipped = (src_canvas->clip_w > 0 && src_canvas->clip_h > 0);
                    if (clipped) {
                        src_canvas->render_buffer->setClipRect(
                            src_canvas->clip_x, src_canvas->clip_y,
                            src_canvas->clip_w, src_canvas->clip_h);
                    }
                    sprite_manager_composite(cmd->canvas_id, src_canvas->render_buffer);
                    if (clipped) src_canvas->render_buffer->clearClipRect();
                }

                // Release mutex if we locked for render_buffer path
                if (cmd->dest_canvas_id == FMRB_CANVAS_RENDER) {
#if defined(CONFIG_IDF_TARGET_LINUX)
                    if (src_canvas->canvas_id == s_smode.owner) screen_mode_try_complete();
                    else screen_mode_late_present(src_canvas->canvas_id);
#endif
                    xSemaphoreGive(g_canvas_mutex);
                    // The frame is committed: let the render loop composite it.
                    graphics_task_note_present();
                }

                return 0;
            }
            break;

        case FMRB_LINK_GFX_EXPORT_FRAME: {
            if (size < sizeof(fmrb_link_graphics_export_frame_t)) break;
            const fmrb_link_graphics_export_frame_t *cmd =
                (const fmrb_link_graphics_export_frame_t*)data;
            const char *path_data = (const char *)(data + sizeof(*cmd));
            uint16_t path_len = cmd->path_len;
            if (sizeof(*cmd) + path_len > size) {
                ESP_LOGE(TAG, "EXPORT_FRAME: path extends beyond payload");
                return -1;
            }
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
            {
                const char *p = path_data;
                int plen = (int)path_len;
                if (plen > 0 && p[0] == '/') { p++; plen--; }
                char full_path[256];
                snprintf(full_path, sizeof(full_path), "flash/%.*s", plen, p);
                export_frame_mkdirs(full_path);

                // Composite here rather than wait for the render task: the
                // command sits right behind the present it belongs to, and
                // that present has not reached the screen yet. Pushing to
                // the display from this task is what we must not do, which
                // is why only the compositing half is called.
                xSemaphoreTake(g_canvas_mutex, portMAX_DELAY);
                // On the alternate screen the picture is the owner's
                // frame alone, as the render task shows it.
                LGFX_Sprite *fb = screen_mode_picture();
                if (!fb) fb = compose_screen_buffer(false);
                bool ok = fb ? export_frame_bmp(fb, full_path) : false;
                // The picture was made in the background's render buffer.
                pp_state->bg_id = 0;
                xSemaphoreGive(g_canvas_mutex);
                if (ok) {
                    ESP_LOGI(TAG, "EXPORT_FRAME: wrote %s", full_path);
                } else {
                    ESP_LOGE(TAG, "EXPORT_FRAME: failed for %s", full_path);
                    return -1;
                }
            }
#else
            // Retro (WROVER) has no encoder and no filesystem worth writing
            // pictures to. Say so once per call and carry on.
            ESP_LOGW(TAG, "EXPORT_FRAME: NOT_SUPPORTED (%.*s)",
                     (int)path_len, path_data);
#endif
            return 0;
        }

        case FMRB_LINK_GFX_CURSOR_SET_POSITION:
            if (size >= sizeof(fmrb_link_graphics_cursor_position_t)) {
                const fmrb_link_graphics_cursor_position_t *cmd = (const fmrb_link_graphics_cursor_position_t*)data;
                g_cursor_x = cmd->x;
                g_cursor_y = cmd->y;
                ESP_LOGD(TAG, "Cursor position updated: (%d, %d)", g_cursor_x, g_cursor_y);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_CURSOR_SET_VISIBLE:
            if (size >= sizeof(fmrb_link_graphics_cursor_visible_t)) {
                const fmrb_link_graphics_cursor_visible_t *cmd = (const fmrb_link_graphics_cursor_visible_t*)data;
                g_cursor_visible = cmd->visible;
                ESP_LOGD(TAG, "Cursor visibility updated: %s", g_cursor_visible ? "visible" : "hidden");
                return 0;
            }
            break;

        case FMRB_LINK_GFX_CREATE_IMAGE_FROM_FILE: {
            if (size < sizeof(fmrb_link_graphics_create_image_from_file_t)) {
                ESP_LOGE(TAG, "CREATE_IMAGE_FROM_FILE: payload too small");
                return -1;
            }
            const fmrb_link_graphics_create_image_from_file_t *cmd =
                (const fmrb_link_graphics_create_image_from_file_t *)data;
            const char *path_data = (const char *)(data + sizeof(*cmd));
            uint16_t path_len = cmd->path_len;

            if (sizeof(*cmd) + path_len > size) {
                ESP_LOGE(TAG, "CREATE_IMAGE_FROM_FILE: path extends beyond payload");
                return -1;
            }

            // Build full path (skip leading '/' to avoid double-slash)
            const char *p = path_data;
            int plen = (int)path_len;
            if (plen > 0 && p[0] == '/') { p++; plen--; }

            char full_path[256];
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
            snprintf(full_path, sizeof(full_path), "flash/%.*s", plen, p);
#else
            snprintf(full_path, sizeof(full_path), "/flash/%.*s", plen, p);
#endif

            // Find free slot
            int slot = -1;
            for (int i = 0; i < MAX_IMAGE_STORE; i++) {
                if (!g_image_store[i].in_use) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) {
                ESP_LOGE(TAG, "CREATE_IMAGE_FROM_FILE: image store full");
                return -1;
            }

            // Read PNG file
            FILE *fp = fopen(full_path, "rb");
            if (!fp) {
                ESP_LOGE(TAG, "CREATE_IMAGE_FROM_FILE: failed to open %s", full_path);
                return -1;
            }

            fseek(fp, 0, SEEK_END);
            long file_size = ftell(fp);
            fseek(fp, 0, SEEK_SET);

            if (file_size <= 0 || file_size > 200000) {
                ESP_LOGE(TAG, "CREATE_IMAGE_FROM_FILE: invalid file size %ld", file_size);
                fclose(fp);
                return -1;
            }

            uint8_t *png_data;
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
            png_data = (uint8_t *)malloc(file_size);
#else
            png_data = (uint8_t *)heap_caps_malloc(file_size, MALLOC_CAP_SPIRAM);
#endif
            if (!png_data) {
                ESP_LOGE(TAG, "CREATE_IMAGE_FROM_FILE: PSRAM alloc failed for %ld bytes", file_size);
                fclose(fp);
                return -1;
            }

            size_t bytes_read = fread(png_data, 1, file_size, fp);
            fclose(fp);

            if ((long)bytes_read != file_size) {
                ESP_LOGE(TAG, "CREATE_IMAGE_FROM_FILE: read error");
                free(png_data);
                return -1;
            }

            // Get PNG dimensions from header (bytes 16-23: width and height as 4-byte big-endian)
            uint16_t png_w = g_lgfx->width();
            uint16_t png_h = g_lgfx->height();
            if (file_size >= 24 && png_data[0] == 0x89 && png_data[1] == 0x50) {
                // A size no picture has (0, or past 16 bits) is a broken file; the
                // decoder's row buffer is worked out from it without a check.
                if ((!png_data[18] && !png_data[19]) || (!png_data[22] && !png_data[23]) ||
                    png_data[16] || png_data[17] || png_data[20] || png_data[21]) {
                    ESP_LOGE(TAG, "CREATE_IMAGE_FROM_FILE: broken PNG header");
                    free(png_data);
                    return -1;
                }
                png_w = (png_data[16] << 24) | (png_data[17] << 16) | (png_data[18] << 8) | png_data[19];
                png_h = (png_data[20] << 24) | (png_data[21] << 16) | (png_data[22] << 8) | png_data[23];
                // Clamp to screen size
                if (png_w > (uint16_t)g_lgfx->width()) png_w = g_lgfx->width();
                if (png_h > (uint16_t)g_lgfx->height()) png_h = g_lgfx->height();
            }

            // Store raw PNG data for direct drawPng at draw time.
            // This ensures correct color rendering because drawPng handles
            // color conversion and alpha blending directly on the target canvas.
            uint16_t new_id = take_free_id(&g_next_image_id, [](uint16_t i) {
                for (int k = 0; k < MAX_IMAGE_STORE; k++) {
                    if (g_image_store[k].in_use && g_image_store[k].image_id == i) return true;
                }
                return false;
            });
            g_image_store[slot].image_id = new_id;
            g_image_store[slot].sprite = nullptr;
            g_image_store[slot].png_data = png_data;  // Transfer ownership
            g_image_store[slot].png_data_len = (uint32_t)file_size;
            g_image_store[slot].width = png_w;
            g_image_store[slot].height = png_h;
            g_image_store[slot].in_use = true;

            ESP_LOGI(TAG, "CREATE_IMAGE_FROM_FILE: id=%u, path=%s, %ux%u",
                    new_id, full_path, png_w, png_h);

            // Send ACK with image_id
            {
                fmrb_link_graphics_image_created_t resp = {
                    .image_id = new_id,
                    .width = png_w,
                    .height = png_h
                };
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
                socket_server_send_ack(msg_type, seq, (const uint8_t *)&resp, sizeof(resp));
#else
                COMM_INTERFACE->send_ack(msg_type, seq, (const uint8_t *)&resp, sizeof(resp));
#endif
            }
            return 1;  // ACK already sent
        }

        case FMRB_LINK_GFX_DRAW_IMAGE: {
            if (size < sizeof(fmrb_link_graphics_draw_image_t)) {
                ESP_LOGE(TAG, "DRAW_IMAGE: payload too small");
                return -1;
            }
            const fmrb_link_graphics_draw_image_t *cmd =
                (const fmrb_link_graphics_draw_image_t *)data;

            // Find image
            image_store_entry_t *entry = NULL;
            for (int i = 0; i < MAX_IMAGE_STORE; i++) {
                if (g_image_store[i].in_use && g_image_store[i].image_id == cmd->image_id) {
                    entry = &g_image_store[i];
                    break;
                }
            }
            if (!entry) {
                ESP_LOGE(TAG, "DRAW_IMAGE: image_id=%u not found", cmd->image_id);
                return -1;
            }

            // Decode fixed-point scale (x256) to float
            float scale_x = (cmd->scale_x_fp8 != 0) ? cmd->scale_x_fp8 / 256.0f : 1.0f;
            float scale_y = (cmd->scale_y_fp8 != 0) ? cmd->scale_y_fp8 / 256.0f : scale_x;

            // Draw PNG directly onto target (correct color/alpha handling)
            if (entry->png_data && entry->png_data_len > 0) {
                PP_DRAWS_ON(cmd->canvas_id == FMRB_CANVAS_SCREEN ? PP_SCREEN : cmd->canvas_id);
                FmrbPngData png(entry->png_data, entry->png_data_len);
                if (cmd->canvas_id == FMRB_CANVAS_SCREEN) {
                    g_lgfx->drawPng(&png,
                                    cmd->x, cmd->y, 0, 0, 0, 0, scale_x, scale_y);
                    ESP_LOGD(TAG, "DRAW_IMAGE: id=%u at (%d,%d) scale=%.2fx%.2f on screen",
                            cmd->image_id, cmd->x, cmd->y, scale_x, scale_y);
                } else {
                    canvas_state_t *canvas = canvas_state_find(cmd->canvas_id);
                    if (canvas && canvas->draw_buffer) {
                        canvas->draw_buffer->drawPng(&png,
                                                     cmd->x, cmd->y, 0, 0, 0, 0, scale_x, scale_y);
                        canvas->dirty = true;
                        ESP_LOGD(TAG, "DRAW_IMAGE: id=%u at (%d,%d) scale=%.2fx%.2f on canvas %u",
                                cmd->image_id, cmd->x, cmd->y, scale_x, scale_y, cmd->canvas_id);
                    } else {
                        ESP_LOGE(TAG, "DRAW_IMAGE: canvas %u not found", cmd->canvas_id);
                        return -1;
                    }
                }
            } else {
                ESP_LOGE(TAG, "DRAW_IMAGE: image_id=%u has no data", cmd->image_id);
                return -1;
            }
            return 0;
        }

        case FMRB_LINK_GFX_DELETE_IMAGE: {
            if (size < sizeof(fmrb_link_graphics_delete_image_t)) {
                ESP_LOGE(TAG, "DELETE_IMAGE: payload too small");
                return -1;
            }
            const fmrb_link_graphics_delete_image_t *cmd =
                (const fmrb_link_graphics_delete_image_t *)data;

            for (int i = 0; i < MAX_IMAGE_STORE; i++) {
                if (g_image_store[i].in_use && g_image_store[i].image_id == cmd->image_id) {
                    if (g_image_store[i].sprite) {
                        g_image_store[i].sprite->deleteSprite();
                        delete g_image_store[i].sprite;
                    }
                    if (g_image_store[i].png_data) {
                        free(g_image_store[i].png_data);
                    }
                    g_image_store[i].in_use = false;
                    g_image_store[i].sprite = nullptr;
                    g_image_store[i].png_data = nullptr;
                    g_image_store[i].png_data_len = 0;
                    ESP_LOGI(TAG, "DELETE_IMAGE: id=%u deleted", cmd->image_id);
                    return 0;
                }
            }
            ESP_LOGW(TAG, "DELETE_IMAGE: id=%u not found", cmd->image_id);
            return 0;
        }

        case FMRB_LINK_GFX_SET_PARTIAL_PRESENT:
            if (size >= sizeof(fmrb_link_graphics_partial_present_t)) {
                graphics_handler_set_partial_present(
                    ((const fmrb_link_graphics_partial_present_t *)data)->on != 0);
                return 0;
            }
            break;

        case FMRB_LINK_GFX_SET_OUTPUT_LEVEL: {
            if (size < 1) return -1;
            uint8_t level = data[0];
#ifndef CONFIG_IDF_TARGET_LINUX
            if (g_lgfx) {
                auto panel = (lgfx::Panel_CVBS*)((lgfx::LGFX_Device*)g_lgfx)->getPanel();
                if (panel) {
                    panel->setOutputLevel(level);
                    ESP_LOGI(TAG, "SET_OUTPUT_LEVEL: %u", level);
                }
            }
#else
            ESP_LOGI(TAG, "SET_OUTPUT_LEVEL: %u (no-op on Linux)", level);
#endif
            return 0;
        }

        case FMRB_LINK_GFX_SET_CHROMA_LEVEL: {
            if (size < 1) return -1;
            uint8_t level = data[0];
#ifndef CONFIG_IDF_TARGET_LINUX
            if (g_lgfx) {
                auto panel = (lgfx::Panel_CVBS*)((lgfx::LGFX_Device*)g_lgfx)->getPanel();
                if (panel) {
                    panel->setChromaLevel(level);
                    ESP_LOGI(TAG, "SET_CHROMA_LEVEL: %u", level);
                }
            }
#else
            ESP_LOGI(TAG, "SET_CHROMA_LEVEL: %u (no-op on Linux)", level);
#endif
            return 0;
        }

        // --- Sprite commands ---

        case FMRB_LINK_GFX_CREATE_SPRITE_IMAGE: {
            if (size < sizeof(fmrb_link_graphics_create_sprite_image_t)) break;
            const fmrb_link_graphics_create_sprite_image_t *cmd =
                (const fmrb_link_graphics_create_sprite_image_t*)data;
            sprite_image_id_t id = sprite_manager_create_image(
                cmd->canvas_id, cmd->width, cmd->height,
                cmd->transparent_color, cmd->use_transparent != 0);
            ESP_LOGI(TAG, "CREATE_SPRITE_IMAGE: canvas=%u, %ux%u -> id=%u",
                     cmd->canvas_id, cmd->width, cmd->height, id);
            // Send ACK with image_id (same pattern as CREATE_CANVAS)
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
            socket_server_send_ack(msg_type, seq, (const uint8_t*)&id, sizeof(id));
#else
            COMM_INTERFACE->send_ack(msg_type, seq, (const uint8_t*)&id, sizeof(id));
#endif
            return 1;  // ACK already sent
        }

        case FMRB_LINK_GFX_DELETE_SPRITE_IMAGE: {
            if (size < sizeof(fmrb_link_graphics_delete_sprite_image_t)) break;
            const fmrb_link_graphics_delete_sprite_image_t *cmd =
                (const fmrb_link_graphics_delete_sprite_image_t*)data;
            sprite_manager_delete_image(cmd->image_id);
            return 0;
        }

        case FMRB_LINK_GFX_SET_SPRITE_IMAGE_TARGET: {
            if (size < sizeof(fmrb_link_graphics_set_sprite_image_target_t)) break;
            const fmrb_link_graphics_set_sprite_image_target_t *cmd =
                (const fmrb_link_graphics_set_sprite_image_target_t*)data;
            // 0 = reset to canvas
            if (cmd->canvas_id == FMRB_CANVAS_SCREEN) {
                g_screen_image_target = cmd->image_id;
            } else {
                canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
                if (!canvas) {
                    ESP_LOGW(TAG, "Sprite image target: no canvas %u", cmd->canvas_id);
                    return -1;
                }
                canvas->image_target = cmd->image_id;
            }
            ESP_LOGD(TAG, "Sprite image target: canvas=%u image=%u",
                     cmd->canvas_id, cmd->image_id);
            return 0;
        }

        case FMRB_LINK_GFX_SET_SPRITE_IMAGE_TRANSPARENT: {
            if (size < sizeof(fmrb_link_graphics_set_sprite_image_transparent_t)) break;
            const fmrb_link_graphics_set_sprite_image_transparent_t *cmd =
                (const fmrb_link_graphics_set_sprite_image_transparent_t*)data;
            if (sprite_manager_set_image_transparent(cmd->image_id, cmd->transparent_color,
                                                     cmd->use_transparent != 0) != 0) {
                ESP_LOGW(TAG, "SET_SPRITE_IMAGE_TRANSPARENT: image %u not found",
                         cmd->image_id);
                return -1;
            }
            return 0;
        }

        case FMRB_LINK_GFX_SPRITE_IMAGE_DATA: {
            if (size < sizeof(fmrb_link_graphics_sprite_image_data_t)) break;
            const fmrb_link_graphics_sprite_image_data_t *cmd =
                (const fmrb_link_graphics_sprite_image_data_t *)data;
            const size_t n = (size_t)cmd->w * cmd->h;
            if (sizeof(*cmd) + n > size) {
                ESP_LOGE(TAG, "SPRITE_IMAGE_DATA: %ux%u extends beyond payload", cmd->w, cmd->h);
                return -1;
            }
            LGFX_Sprite *spr = (LGFX_Sprite *)sprite_manager_get_image_sprite(cmd->image_id);
            uint8_t *buf = spr ? (uint8_t *)spr->getBuffer() : nullptr;
            if (!buf) {
                ESP_LOGE(TAG, "SPRITE_IMAGE_DATA: image %u not found", cmd->image_id);
                return -1;
            }
            // RGB332 straight into the RGB332 buffer, rows clipped to the image.
            const uint8_t *px = data + sizeof(*cmd);
            const int iw = spr->width();
            const int ih = spr->height();
            int x0 = cmd->x < 0 ? 0 : cmd->x;
            int x1 = cmd->x + (int)cmd->w;
            if (x1 > iw) x1 = iw;
            for (int r = 0; r < (int)cmd->h && x0 < x1; r++) {
                int y = cmd->y + r;
                if (y < 0 || y >= ih) continue;
                memcpy(buf + (size_t)y * iw + x0, px + (size_t)r * cmd->w + (x0 - cmd->x),
                       (size_t)(x1 - x0));
            }
            return 0;
        }

        case FMRB_LINK_GFX_LOAD_SPRITE_IMAGE_BMP: {
            if (size < sizeof(fmrb_link_graphics_load_sprite_image_bmp_t)) break;
            const fmrb_link_graphics_load_sprite_image_bmp_t *cmd =
                (const fmrb_link_graphics_load_sprite_image_bmp_t*)data;
            const char *path_data = (const char *)(data + sizeof(*cmd));
            uint16_t path_len = cmd->path_len;

            if (sizeof(*cmd) + path_len > size) {
                ESP_LOGE(TAG, "LOAD_SPRITE_BMP: path extends beyond payload");
                return -1;
            }

            // Build full path
            const char *p = path_data;
            int plen = (int)path_len;
            if (plen > 0 && p[0] == '/') { p++; plen--; }

            char full_path[256];
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
            snprintf(full_path, sizeof(full_path), "flash/%.*s", plen, p);
#else
            snprintf(full_path, sizeof(full_path), "/flash/%.*s", plen, p);
#endif

            // Get sprite image buffer
            LGFX_Sprite *spr = (LGFX_Sprite*)sprite_manager_get_image_sprite(cmd->image_id);
            if (!spr) {
                ESP_LOGE(TAG, "LOAD_SPRITE_BMP: image %u not found", cmd->image_id);
                return -1;
            }

            uint16_t img_w, img_h;
            sprite_manager_get_image_size(cmd->image_id, &img_w, &img_h);

            // The picture is an 8-bit BMP or a PNG; the first bytes tell.
            FILE *fp = fopen(full_path, "rb");
            if (!fp) {
                ESP_LOGE(TAG, "LOAD_SPRITE_BMP: cannot open %s", full_path);
                return -1;
            }

            fseek(fp, 0, SEEK_END);
            long file_size = ftell(fp);
            fseek(fp, 0, SEEK_SET);

            if (file_size <= 0 || file_size > GH_SPRITE_BMP_MAX_FILE) {
                ESP_LOGE(TAG, "LOAD_SPRITE_BMP: invalid size %ld", file_size);
                fclose(fp);
                return -1;
            }

            static const uint8_t k_png_sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
            uint8_t head[8] = {0};
            size_t head_len = fread(head, 1, sizeof(head), fp);
            fseek(fp, 0, SEEK_SET);
            const bool is_png = head_len == sizeof(head) &&
                                memcmp(head, k_png_sig, sizeof(head)) == 0;

            if (is_png) {
                // A PNG goes straight into the RGB332 sprite through pngle
                // with the system's colour rule (fmrb_png332_pngle.h): the top
                // 3/3/2 bits, so a palette made of expanded RGB332 colours
                // gives back the same pixel values a BMP holds, and a
                // transparent pixel (alpha below 128, tRNS) becomes 0x01
                // instead of being left as the buffer was. The file sits in
                // PSRAM on the board, not in the internal RAM the BMP below
                // takes.
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
                uint8_t *png_buf = (uint8_t *)malloc(file_size);
#else
                uint8_t *png_buf = (uint8_t *)heap_caps_malloc(file_size, MALLOC_CAP_SPIRAM);
#endif
                if (!png_buf) {
                    ESP_LOGE(TAG, "LOAD_SPRITE_BMP: alloc failed");
                    fclose(fp);
                    return -1;
                }
                size_t got = fread(png_buf, 1, file_size, fp);
                fclose(fp);
                // drawPng's own decoder state (44 KB, kept by LovyanGFX) is
                // let go first, so only one is held at a time.
                spr->releasePngMemory();
                sprite_png_dst_t dst = { (uint8_t *)spr->getBuffer(), spr->width() };
                bool ok = (long)got == file_size && dst.buf &&
                          fmrb_png332_pngle_decode(png_buf, (size_t)file_size, img_w, img_h,
                                                   sprite_png_put, &dst, nullptr, nullptr) ==
                              FMRB_PNG332_PNGLE_OK;
                free(png_buf);
                if (!ok) {
                    ESP_LOGE(TAG, "LOAD_SPRITE_BMP: PNG decode failed for %s", full_path);
                    return -1;
                }
                ESP_LOGI(TAG, "LOAD_SPRITE_BMP: loaded %s (PNG) into image %u",
                         full_path, cmd->image_id);
                return 0;
            }

            uint8_t *bmp_buf = (uint8_t *)malloc(file_size);
            if (!bmp_buf) {
                ESP_LOGE(TAG, "LOAD_SPRITE_BMP: alloc failed");
                fclose(fp);
                return -1;
            }

            size_t bytes_read = fread(bmp_buf, 1, file_size, fp);
            fclose(fp);

            if ((long)bytes_read != file_size) {
                free(bmp_buf);
                return -1;
            }

            // Parse BMP
            fmrb_bmp332_t bmp;
            if (fmrb_bmp332_parse(bmp_buf, (size_t)file_size, &bmp) != 0) {
                ESP_LOGE(TAG, "LOAD_SPRITE_BMP: parse failed for %s", full_path);
                free(bmp_buf);
                return -1;
            }

            // Copy pixels to sprite buffer (clamp to sprite size)
            uint16_t copy_w = (bmp.width < img_w) ? bmp.width : img_w;
            uint16_t copy_h = (bmp.height < img_h) ? bmp.height : img_h;
            for (uint16_t y = 0; y < copy_h; y++) {
                for (uint16_t x = 0; x < copy_w; x++) {
                    spr->drawPixel(x, y, bmp.pixels[y * bmp.width + x]);
                }
            }

            free(bmp_buf);
            ESP_LOGI(TAG, "LOAD_SPRITE_BMP: loaded %s (%ux%u) into image %u",
                     full_path, bmp.width, bmp.height, cmd->image_id);
            return 0;
        }

        case FMRB_LINK_GFX_CREATE_SPRITE_INSTANCE: {
            if (size < sizeof(fmrb_link_graphics_create_sprite_instance_t)) break;
            const fmrb_link_graphics_create_sprite_instance_t *cmd =
                (const fmrb_link_graphics_create_sprite_instance_t*)data;
            // Copy image_ids to avoid unaligned access on packed struct; a
            // count past the slots is refused by the create below.
            uint16_t image_ids_copy[FMRB_SPRITE_MAX_FRAMES];
            uint8_t n_ids = cmd->frame_count <= FMRB_SPRITE_MAX_FRAMES ? cmd->frame_count : 0;
            memcpy(image_ids_copy, cmd->image_ids, sizeof(uint16_t) * n_ids);
            sprite_instance_id_t id = sprite_manager_create_instance(
                cmd->canvas_id, image_ids_copy, cmd->frame_count,
                cmd->x, cmd->y, cmd->z_order);
            ESP_LOGD(TAG, "CREATE_SPRITE_INSTANCE: canvas=%u, frames=%u -> id=%u",
                     cmd->canvas_id, cmd->frame_count, id);
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
            socket_server_send_ack(msg_type, seq, (const uint8_t*)&id, sizeof(id));
#else
            COMM_INTERFACE->send_ack(msg_type, seq, (const uint8_t*)&id, sizeof(id));
#endif
            return 1;  // ACK already sent
        }

        case FMRB_LINK_GFX_DELETE_SPRITE_INSTANCE: {
            if (size < sizeof(fmrb_link_graphics_delete_sprite_instance_t)) break;
            const fmrb_link_graphics_delete_sprite_instance_t *cmd =
                (const fmrb_link_graphics_delete_sprite_instance_t*)data;
            sprite_manager_delete_instance(cmd->instance_id);
            return 0;
        }

        case FMRB_LINK_GFX_SPRITE_INSTANCE_MOVE: {
            if (size < sizeof(fmrb_link_graphics_sprite_instance_move_t)) break;
            const fmrb_link_graphics_sprite_instance_move_t *cmd =
                (const fmrb_link_graphics_sprite_instance_move_t*)data;
            sprite_manager_move_instance(cmd->instance_id, cmd->x, cmd->y);
            return 0;
        }

        case FMRB_LINK_GFX_SPRITE_INSTANCE_SET_VISIBLE: {
            if (size < sizeof(fmrb_link_graphics_sprite_instance_set_visible_t)) break;
            const fmrb_link_graphics_sprite_instance_set_visible_t *cmd =
                (const fmrb_link_graphics_sprite_instance_set_visible_t*)data;
            sprite_manager_set_instance_visible(cmd->instance_id, cmd->visible != 0);
            return 0;
        }

        case FMRB_LINK_GFX_SPRITE_INSTANCE_SET_FRAME: {
            if (size < sizeof(fmrb_link_graphics_sprite_instance_set_frame_t)) break;
            const fmrb_link_graphics_sprite_instance_set_frame_t *cmd =
                (const fmrb_link_graphics_sprite_instance_set_frame_t*)data;
            sprite_manager_set_instance_frame(cmd->instance_id, cmd->frame_index);
            return 0;
        }

        case FMRB_LINK_GFX_SET_SPRITE_SOURCE: {
            if (size < sizeof(fmrb_link_graphics_set_sprite_source_t)) break;
            const fmrb_link_graphics_set_sprite_source_t *cmd =
                (const fmrb_link_graphics_set_sprite_source_t*)data;
            sprite_manager_set_instance_source(cmd->instance_id, cmd->x, cmd->y,
                                               cmd->w, cmd->h);
            return 0;
        }

        case FMRB_LINK_GFX_SET_SPRITE_Z: {
            if (size < sizeof(fmrb_link_graphics_set_sprite_z_t)) break;
            const fmrb_link_graphics_set_sprite_z_t *cmd =
                (const fmrb_link_graphics_set_sprite_z_t*)data;
            sprite_manager_set_instance_z(cmd->instance_id, cmd->z);
            return 0;
        }

        case FMRB_LINK_GFX_DELETE_ALL_SPRITES: {
            if (size < sizeof(fmrb_link_graphics_delete_all_sprites_t)) break;
            const fmrb_link_graphics_delete_all_sprites_t *cmd =
                (const fmrb_link_graphics_delete_all_sprites_t*)data;
            sprite_manager_delete_all_for_canvas(cmd->canvas_id);
            return 0;
        }

        // ---------- GfxBlock VM ----------
        case FMRB_LINK_GFX_DEFINE_PROG: {
            if (size < sizeof(fmrb_link_graphics_define_prog_t)) break;
            const fmrb_link_graphics_define_prog_t *cmd =
                (const fmrb_link_graphics_define_prog_t*)data;
            size_t expected = sizeof(*cmd) + cmd->bytecode_len + cmd->strtable_len;
            if (size < expected) {
                ESP_LOGE(TAG, "DEFINE_PROG: truncated payload (got=%zu expected=%zu)",
                         size, expected);
                return -1;
            }
            const uint8_t *bytecode = data + sizeof(*cmd);
            const uint8_t *strtable = bytecode + cmd->bytecode_len;

            uint8_t prog_id = gfx_vm_define_prog(cmd->canvas_id,
                                                 bytecode, cmd->bytecode_len,
                                                 strtable, cmd->strtable_len);
            // Sync reply: single byte prog_id
#if defined(CONFIG_IDF_TARGET_LINUX) || defined(LGFX_USE_SDL)
            socket_server_send_ack(msg_type, seq, &prog_id, sizeof(prog_id));
#else
            COMM_INTERFACE->send_ack(msg_type, seq, &prog_id, sizeof(prog_id));
#endif
            return 1;  // ACK already sent
        }

        case FMRB_LINK_GFX_EXEC_PROG: {
            if (size < sizeof(fmrb_link_graphics_exec_prog_t)) break;
            const fmrb_link_graphics_exec_prog_t *cmd =
                (const fmrb_link_graphics_exec_prog_t*)data;
            size_t expected = sizeof(*cmd) + (size_t)cmd->reg_count * 3;
            if (size < expected) {
                ESP_LOGE(TAG, "EXEC_PROG: truncated payload (got=%zu expected=%zu)",
                         size, expected);
                return -1;
            }
            const uint8_t *reg_updates = data + sizeof(*cmd);

            canvas_state_t* canvas = canvas_state_find(cmd->canvas_id);
            if (!canvas || !canvas->draw_buffer) {
                ESP_LOGE(TAG, "EXEC_PROG: canvas %u not found", cmd->canvas_id);
                return -1;
            }
            PP_DRAWS_ON(cmd->canvas_id);
            gfx_vm_exec_prog(cmd->canvas_id, cmd->prog_id,
                             reg_updates, cmd->reg_count,
                             (void *)canvas->draw_buffer);
            canvas->dirty = true;
            return 0;
        }

        case FMRB_LINK_GFX_DELETE_PROG: {
            if (size < sizeof(fmrb_link_graphics_delete_prog_t)) break;
            const fmrb_link_graphics_delete_prog_t *cmd =
                (const fmrb_link_graphics_delete_prog_t*)data;
            gfx_vm_delete_prog(cmd->prog_id);
            return 0;
        }

        default:
            ESP_LOGE(TAG, "Unknown graphics command: 0x%02x", cmd_type);
            return -1;
    }

    ESP_LOGE(TAG, "Invalid command size for type 0x%02x (size=%zu)", cmd_type, size);
    return -1;
}
