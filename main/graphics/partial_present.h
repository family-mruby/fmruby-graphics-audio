#pragma once

// Composite and push only what changed (fmruby-core
// doc/reference/partial_present.md).
//
// graphics_handler describes the picture of a frame as a list of layers; this
// file keeps the previous list, finds what differs, composites those
// rectangles into a screen buffer of its own and pushes them to the display.
// What an app drew is found when it is committed (pp_commit), by comparing the
// draw buffer with the render buffer. Nothing here knows the link commands.
//
// Everything but pp_init is called with the canvas mutex held.
//
// A build with FMRB_PARTIAL_PRESENT=2 compares every frame with a whole one
// (pp_check in graphics_handler.cpp).

#include <stdint.h>
#include "fmrb_link_protocol.h"
#include <LovyanGFX.hpp>

#define PP_MAX_LAYERS 16
#define PP_MAX_RECTS  6

typedef struct { int16_t x0, y0, x1, y1; } pp_rect_t;   // [x0, x1) x [y0, y1)

// graphics_handler's side of the state: read and written by the task that
// handles the commands and by the one that renders.
typedef struct {
    bool on;                       // render task: what the frames are drawn with
    volatile bool want;            // what was asked for
    volatile bool bg_touched;      // the background was drawn on since the last frame
    volatile bool screen_touched;  // something was drawn on the display itself
    volatile uint16_t drawing;     // the canvas the current command draws on, 0 = none
    uint16_t bg_id;                // the background of the last frame, 0 = none
    uint32_t present_count;        // for the statistics
} pp_state_t;

// In PSRAM (made by pp_init, NULL before): the only thing in internal RAM is
// this pointer. Nothing of it is touched from an interrupt.
extern pp_state_t *pp_state;

bool pp_init(void);

// One canvas as the compositor sees it. Compared with memcmp: zero it first.
// Anything new that decides how a canvas looks on the screen has to be added
// here, or a change of it leaves the old picture on the display.
typedef struct {
    const uint8_t *buf;          // render buffer, RGB332, stride = w
    int16_t x, y, w, h;
    uint16_t id;
    uint8_t keyed, key;          // pixels of this colour are see-through
    uint8_t region_count;        // > 0: only these parts are shown
    uint8_t pad[7];
    fmrb_link_graphics_composite_region_t regions[FMRB_LINK_MAX_COMPOSITE_REGIONS];
} pp_layer_t;

// The cursor, on top of everything.
typedef struct {
    LGFX_Sprite *sprite;         // NULL: not shown
    int16_t x, y, w, h;
    uint32_t key;                // its see-through colour
} pp_overlay_t;

typedef struct {
    LovyanGFX *display;
    pp_layer_t *layers;          // bottom first; layers[0] covers the screen
    int count;
    int w, h;                    // the screen (the background canvas) in pixels
    pp_overlay_t cursor;
} pp_scene_t;

// The layer array to fill for the next pp_render (zeroed), or NULL without
// memory for the screen buffer: draw the whole frame then.
pp_layer_t *pp_begin(int w, int h);

// Returns the pixels composited: 0 = nothing had changed.
int32_t pp_render(const pp_scene_t *scene);

// Draw everything next time.
void pp_force(void);

// Copies what differs from draw to render (both w x h, RGB332) and notes it as
// the canvas's change.
void pp_commit(uint16_t canvas_id, const uint8_t *draw, uint8_t *render, int w, int h);

// Notes a change of a canvas's render buffer, in canvas coordinates. Whatever
// writes there without pp_commit has to call it.
void pp_note(uint16_t canvas_id, int x0, int y0, int x1, int y1);

// What the last pp_render drew (0 rectangles: nothing).
int pp_last_rects(const pp_rect_t **rects);
