#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <cstring>
#include <cstdlib>
#include <new>

#include "partial_present.h"

extern "C" {
#include "esp_log.h"
#ifndef CONFIG_IDF_TARGET_LINUX
#include "esp_heap_caps.h"
#endif
}

static const char *TAG = "partial";

// Two rectangles become one when that adds fewer pixels than a rectangle of
// its own costs.
#define JOIN_PIXELS 200
// Rows without a change that end a rectangle of a commit.
#define GAP_ROWS 4

typedef struct { pp_rect_t r[PP_MAX_RECTS]; int n; } rect_list_t;

typedef struct {
    pp_state_t shared;               // first: pp_state points here
    pp_layer_t layers[2][PP_MAX_LAYERS];
    int count[2];
    int cur;                         // the list being filled; the other is what is shown
    pp_overlay_t cursor;             // as shown
    struct { uint16_t id; rect_list_t list; } content[PP_MAX_LAYERS];
    rect_list_t damage;
    int w, h;                        // of the screen buffer
    bool force;
    LGFX_Sprite *screen;             // what is shown, the cursor included
    uint8_t *screen_mem;
    alignas(LGFX_Sprite) uint8_t screen_obj[sizeof(LGFX_Sprite)];
} pp_all_t;

pp_state_t *pp_state;
#define S ((pp_all_t *)pp_state)

static void *pp_alloc(size_t size)
{
#ifdef CONFIG_IDF_TARGET_LINUX
    return calloc(1, size);
#else
    return heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM);
#endif
}

bool pp_init(void)
{
    if (pp_state) {   // graphics_handler started again: nothing it shows is left
        pp_state->bg_id = 0;
        S->force = true;
        return true;
    }
    pp_all_t *all = (pp_all_t *)pp_alloc(sizeof(pp_all_t));
    if (!all) return false;
    all->shared.on = true;
    all->shared.want = true;
    all->shared.bg_touched = true;
    all->force = true;
    pp_state = &all->shared;
    return true;
}

// ---- Rectangles ----

static inline int32_t area(const pp_rect_t *r)
{
    return (int32_t)(r->x1 - r->x0) * (r->y1 - r->y0);
}

static pp_rect_t join(const pp_rect_t *a, const pp_rect_t *b)
{
    pp_rect_t u = *a;
    if (b->x0 < u.x0) u.x0 = b->x0;
    if (b->y0 < u.y0) u.y0 = b->y0;
    if (b->x1 > u.x1) u.x1 = b->x1;
    if (b->y1 > u.y1) u.y1 = b->y1;
    return u;
}

static int32_t join_cost(const pp_rect_t *a, const pp_rect_t *b)
{
    pp_rect_t u = join(a, b);
    return area(&u) - area(a) - area(b);
}

// Nothing is ever dropped: with the list full, the two cheapest to join
// become one.
static void list_add(rect_list_t *l, int x0, int y0, int x1, int y1)
{
    if (x0 >= x1 || y0 >= y1) return;
    pp_rect_t a = {(int16_t)x0, (int16_t)y0, (int16_t)x1, (int16_t)y1};
    for (;;) {
        int i = 0;
        while (i < l->n && join_cost(&a, &l->r[i]) >= JOIN_PIXELS) i++;
        if (i == l->n) {
            if (l->n < PP_MAX_RECTS) { l->r[l->n++] = a; return; }
            i = 0;
            for (int k = 1; k < l->n; k++) {
                if (join_cost(&a, &l->r[k]) < join_cost(&a, &l->r[i])) i = k;
            }
        }
        a = join(&a, &l->r[i]);
        l->r[i] = l->r[--l->n];   // the joined one may reach another
    }
}

static inline int imax(int a, int b) { return a > b ? a : b; }
static inline int imin(int a, int b) { return a < b ? a : b; }

// Screen coordinates, cut to the screen.
static void damage_add(int x0, int y0, int x1, int y1)
{
    list_add(&S->damage, imax(x0, 0), imax(y0, 0), imin(x1, S->w), imin(y1, S->h));
}

// ---- What an app drew ----

static rect_list_t *content_of(uint16_t id, bool make)
{
    for (int i = 0; i < PP_MAX_LAYERS; i++) {
        if (S->content[i].id == id) return &S->content[i].list;
    }
    if (!make) return nullptr;
    for (int i = 0; i < PP_MAX_LAYERS; i++) {
        if (S->content[i].id == 0) {
            S->content[i].id = id;
            S->content[i].list.n = 0;
            return &S->content[i].list;
        }
    }
    return nullptr;
}

void pp_note(uint16_t canvas_id, int x0, int y0, int x1, int y1)
{
    if (!pp_state->on) return;   // whole frames, nothing to find
    rect_list_t *l = content_of(canvas_id, true);
    if (l) list_add(l, x0, y0, x1, y1);
    else S->force = true;
}

// The first and last+1 differing byte of a row, or false when it is equal.
// Whole words where the two have the same alignment (they are canvas buffers
// of the same layout, so they do).
static bool row_diff(const uint8_t *a, const uint8_t *b, int n, int *first, int *last)
{
    int i = 0;
    if ((((uintptr_t)a ^ (uintptr_t)b) & 3) == 0) {
        while (i < n && ((uintptr_t)(a + i) & 3) && a[i] == b[i]) i++;
        if (((uintptr_t)(a + i) & 3) == 0) {
            const uint32_t *wa = (const uint32_t *)(a + i), *wb = (const uint32_t *)(b + i);
            while (i + 4 <= n && *wa == *wb) { wa++; wb++; i += 4; }
        }
    }
    while (i < n && a[i] == b[i]) i++;
    if (i == n) return false;
    *first = i;
    int e = n;
    if ((((uintptr_t)a ^ (uintptr_t)b) & 3) == 0) {
        while (e > i && ((uintptr_t)(a + e) & 3) && a[e - 1] == b[e - 1]) e--;
        if (((uintptr_t)(a + e) & 3) == 0) {
            while (e - 4 > i && *(const uint32_t *)(a + e - 4) == *(const uint32_t *)(b + e - 4)) e -= 4;
        }
    }
    while (a[e - 1] == b[e - 1]) e--;
    *last = e;
    return true;
}

void pp_commit(uint16_t canvas_id, const uint8_t *draw, uint8_t *render, int w, int h)
{
    int x0 = 0, x1 = 0, y0 = -1, last_y = 0;
    for (int y = 0; y < h; y++, draw += w, render += w) {
        int a, b;
        if (!row_diff(draw, render, w, &a, &b)) continue;
        memcpy(render + a, draw + a, (size_t)(b - a));
        if (y0 >= 0 && y - last_y > GAP_ROWS) {
            pp_note(canvas_id, x0, y0, x1, last_y + 1);
            y0 = -1;
        }
        if (y0 < 0) { y0 = y; x0 = a; x1 = b; }
        if (a < x0) x0 = a;
        if (b > x1) x1 = b;
        last_y = y;
    }
    if (y0 >= 0) pp_note(canvas_id, x0, y0, x1, last_y + 1);
}

// ---- Finding what changed ----

static const pp_layer_t *layer_find(const pp_layer_t *l, int n, uint16_t id)
{
    for (int i = 0; i < n; i++) if (l[i].id == id) return &l[i];
    return nullptr;
}

static void damage_layer(const pp_layer_t *l)
{
    damage_add(l->x, l->y, l->x + l->w, l->y + l->h);
}

// A change inside a canvas, where the canvas shows it.
static void damage_content(const pp_layer_t *l, const pp_rect_t *r)
{
    if (l->region_count == 0) {
        damage_add(l->x + r->x0, l->y + r->y0, l->x + r->x1, l->y + r->y1);
        return;
    }
    for (int i = 0; i < l->region_count; i++) {
        const fmrb_link_graphics_composite_region_t *g = &l->regions[i];
        const int dx = l->x + g->dst_x - g->src_x, dy = l->y + g->dst_y - g->src_y;
        damage_add(dx + imax(r->x0, g->src_x), dy + imax(r->y0, g->src_y),
                   dx + imin(r->x1, g->src_x + g->w), dy + imin(r->y1, g->src_y + g->h));
    }
}

static void find_damage(const pp_layer_t *now, int n, const pp_layer_t *was, int m)
{
    for (int i = 0; i < m; i++) {
        if (!layer_find(now, n, was[i].id)) damage_layer(&was[i]);
    }
    // The canvases in both lists, in step: one whose place among them moved
    // is over or under another one than before.
    int k = 0;
    for (int i = 0; i < n; i++) {
        const pp_layer_t *old = layer_find(was, m, now[i].id);
        if (!old) { damage_layer(&now[i]); continue; }
        while (k < m && !layer_find(now, n, was[k].id)) k++;
        const bool moved = (k >= m || was[k].id != now[i].id);
        k++;
        if (moved || memcmp(old, &now[i], sizeof(*old)) != 0) {
            damage_layer(old);
            damage_layer(&now[i]);
            continue;
        }
        const rect_list_t *c = content_of(now[i].id, false);
        for (int r = 0; c && r < c->n; r++) damage_content(&now[i], &c->r[r]);
    }
}

// ---- Compositing one rectangle ----

static void blit(const pp_layer_t *l, bool keyed, int sx, int sy, int dx, int dy, int w, int h,
                 const pp_rect_t *clip)
{
    // Cut to the canvas, then to the rectangle.
    if (sx < 0) { w += sx; dx -= sx; sx = 0; }
    if (sy < 0) { h += sy; dy -= sy; sy = 0; }
    w = imin(w, l->w - sx);
    h = imin(h, l->h - sy);
    if (dx < clip->x0) { const int d = clip->x0 - dx; w -= d; sx += d; dx += d; }
    if (dy < clip->y0) { const int d = clip->y0 - dy; h -= d; sy += d; dy += d; }
    w = imin(w, clip->x1 - dx);
    h = imin(h, clip->y1 - dy);
    if (w <= 0 || h <= 0) return;
    const uint8_t *sp = l->buf + (size_t)sy * l->w + sx;
    uint8_t *dp = S->screen_mem + (size_t)dy * S->w + dx;
    const uint8_t key = l->key;
    for (; h > 0; h--, sp += l->w, dp += S->w) {
        if (!keyed) { memcpy(dp, sp, (size_t)w); continue; }
        for (int x = 0; x < w; x++) {
            const uint8_t c = sp[x];
            if (c != key) dp[x] = c;
        }
    }
}

static void draw_overlay(const pp_overlay_t *o, const pp_rect_t *r)
{
    if (!o->sprite) return;
    if (o->x >= r->x1 || o->y >= r->y1 || o->x + o->w <= r->x0 || o->y + o->h <= r->y0) return;
    S->screen->setClipRect(r->x0, r->y0, r->x1 - r->x0, r->y1 - r->y0);
    o->sprite->pushSprite(S->screen, o->x, o->y, o->key);
    S->screen->clearClipRect();
}

static void compose_rect(const pp_scene_t *sc, const pp_rect_t *r)
{
    for (int i = 0; i < sc->count; i++) {
        const pp_layer_t *l = &sc->layers[i];
        if (l->region_count == 0) {
            blit(l, l->keyed, 0, 0, l->x, l->y, l->w, l->h, r);
            continue;
        }
        for (int g = 0; g < l->region_count; g++) {
            const fmrb_link_graphics_composite_region_t *q = &l->regions[g];
            blit(l, q->use_transparent, q->src_x, q->src_y, l->x + q->dst_x, l->y + q->dst_y,
                 q->w, q->h, r);
        }
    }
    draw_overlay(&sc->cursor, r);
}

// ---- A frame ----

pp_layer_t *pp_begin(int w, int h)
{
    if (S->w != w || S->h != h) {
        if (S->screen) S->screen->~LGFX_Sprite();
        free(S->screen_mem);
        S->screen = nullptr;
        S->w = S->h = 0;
        S->screen_mem = (uint8_t *)pp_alloc((size_t)w * h);
        if (!S->screen_mem) return nullptr;
        S->screen = new (S->screen_obj) LGFX_Sprite();
        S->screen->setColorDepth(8);
        S->screen->setBuffer(S->screen_mem, w, h, 8);
        S->w = w;
        S->h = h;
        S->force = true;
        ESP_LOGI(TAG, "screen buffer %dx%d", w, h);
    }
    memset(S->layers[S->cur], 0, sizeof(S->layers[0]));
    return S->layers[S->cur];
}

void pp_force(void)
{
    S->force = true;
}

int pp_last_rects(const pp_rect_t **rects)
{
    *rects = S->damage.r;
    return S->damage.n;
}

static bool overlay_same(const pp_overlay_t *a, const pp_overlay_t *b)
{
    return a->sprite == b->sprite &&
           (!a->sprite || (a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h));
}

int32_t pp_render(const pp_scene_t *sc)
{
    const int cur = S->cur;
    S->damage.n = 0;
    if (!S->force) {
        find_damage(sc->layers, sc->count, S->layers[cur ^ 1], S->count[cur ^ 1]);
        const pp_overlay_t *a = &S->cursor, *b = &sc->cursor;
        if (!overlay_same(a, b)) {
            if (a->sprite) damage_add(a->x, a->y, a->x + a->w, a->y + a->h);
            if (b->sprite) damage_add(b->x, b->y, b->x + b->w, b->y + b->h);
        }
    }
    int32_t px = 0;
    for (int i = 0; i < S->damage.n; i++) px += area(&S->damage.r[i]);
    if (S->force || px >= (int32_t)S->w * S->h) {
        // Rectangles may overlap; never do more than the whole screen once.
        S->damage.n = 1;
        S->damage.r[0] = {0, 0, (int16_t)S->w, (int16_t)S->h};
        px = (int32_t)S->w * S->h;
    }
    S->force = false;
    S->count[cur] = sc->count;
    S->cursor = sc->cursor;
    S->cur = cur ^ 1;
    for (int i = 0; i < PP_MAX_LAYERS; i++) S->content[i].id = 0;

    for (int i = 0; i < S->damage.n; i++) compose_rect(sc, &S->damage.r[i]);
    for (int i = 0; i < S->damage.n; i++) {
        const pp_rect_t *r = &S->damage.r[i];
        sc->display->setClipRect(r->x0, r->y0, r->x1 - r->x0, r->y1 - r->y0);
        S->screen->pushSprite(sc->display, 0, 0);
    }
    if (S->damage.n) sc->display->clearClipRect();
    return px;
}
