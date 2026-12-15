// =====================================================================
//  Santa's Run  --  santasrun.c
//  Port of xmas2012 (pagecamel_cavac .../demos/xmas2012/index.html).
//  Coordinates, speeds and the state machine are the original's; only
//  the viewport is wider (800 instead of 640) and the canvas calls
//  became PPA jobs.
// =====================================================================

#include "santasrun.h"
#include "ppa_queue.h"

#define SANTA_X 200  // santa's normal screen x (drawn at SANTA_X + offsx)
#define SANTA_Y 375
#define SANTA_W 72
#define SANTA_H 105

#define YELLOW_X 10
#define YELLOW_Y 375
#define YELLOW_W 100
#define YELLOW_H 105

#define FLAKE_NEAR   64  // foreground flakes (type 0,1) and their sheet size
#define FLAKE_FAR    32  // background flakes (type 2..4)
#define FLAKE_FRAMES 60  // frames per flake sheet

// The tree strip has to span the world exactly for the one-blit drawing in
// draw_trees() to reproduce the original's world wrap, and it has to reach the
// bottom of the screen for the trees' feet to land on the snow.
_Static_assert(SANTASRUN_STRIP_W == SANTASRUN_WORLD_W, "tree strip must be exactly as wide as the world");
_Static_assert(SANTASRUN_TREE_Y + SANTASRUN_STRIP_H == SANTASRUN_VIEW_H,
               "tree strip must run from TREE_Y to the bottom of the screen");

// Deterministic xorshift instead of Math.random(), so the scene looks the
// same on every run (and on the emulator).
static int rnd(santasrun_t* s, int limit) {
    s->rng ^= s->rng << 13;
    s->rng ^= s->rng >> 17;
    s->rng ^= s->rng << 5;
    return (int)(s->rng % (uint32_t)limit);
}

void santasrun_init(santasrun_t* s) {
    s->bgx         = 3;
    s->state       = 0;
    s->frame       = 0;
    s->count       = 0;
    s->dir         = 0;
    s->offsx       = 0;
    s->clock       = 0;
    s->yellowcount = 0;
    s->yellowframe = 0;
    s->rng         = 0x9e3779b9u;

    for (int i = 0; i < SANTASRUN_FLAKES; i++) {
        santasrun_flake_t* f = &s->flake[i];
        f->x                 = rnd(s, SANTASRUN_WORLD_W);
        f->y                 = rnd(s, SANTASRUN_VIEW_H);
        f->vx                = rnd(s, 5) - 2;
        f->vy                = rnd(s, 3) + 5;
        // The original wrote Math.floor(Math.random(58)) + 1: Math.random
        // ignores its argument, so every flake started at frame 1 and the
        // whole field flapped in lockstep. Spreading the start frames is
        // what that line was clearly meant to do.
        f->step              = rnd(s, FLAKE_FRAMES);
        if (i < SANTASRUN_FLAKES / 5) {
            f->type  = rnd(s, 2);
            f->vx   *= 2;
            f->vy   += 3;
        } else {
            f->type = rnd(s, 3) + 2;
        }
    }
}

void santasrun_step(santasrun_t* s) {
    // "Flaky" physics
    for (int i = 0; i < SANTASRUN_FLAKES; i++) {
        santasrun_flake_t* f  = &s->flake[i];
        f->x                 += f->vx;
        if (f->x > SANTASRUN_WORLD_W && f->vx > 0) {
            f->x = -FLAKE_NEAR;
        } else if (f->x < -FLAKE_NEAR && f->vx < 0) {
            f->x = SANTASRUN_WORLD_W + FLAKE_NEAR;
        }
        f->y += f->vy;
        if (f->y > SANTASRUN_VIEW_H) {
            f->y = -FLAKE_NEAR;
        }
        f->step = (f->step + 1) % FLAKE_FRAMES;
    }

    // Santa state machine (see santasrun.h)
    if (s->state == 0) {
        if (s->bgx != 1500) {
            s->bgx = (s->bgx + 3) % SANTASRUN_WORLD_W;
        } else {
            s->yellowcount = (s->yellowcount + 1) % 3;
            if (s->yellowcount == 2) {
                s->state = 1;
            } else {
                s->bgx = (s->bgx + 3) % SANTASRUN_WORLD_W;
            }
        }
    } else if (s->state == 1) {
        if (s->offsx < 130) {
            s->offsx += 3;
        } else {
            s->state = 2;
            s->dir   = 1;
        }
    } else if (s->state == 2) {
        if (s->offsx > -100) {
            s->offsx -= 3;
        } else {
            s->state       = 3;
            s->clock       = 0;
            s->yellowframe = 0;
        }
    } else if (s->state == 3) {
        s->clock++;
        if (s->clock > 150 && s->clock < 500) {
            if ((s->clock % 4) == 0) {
                s->yellowframe = (s->yellowframe + 1) % 7;  // the yellow snow shimmers
            }
        } else if (s->clock > 650) {
            s->state = 4;
            s->dir   = 0;
        }
    } else if (s->state == 4) {
        if (s->offsx < 0) {
            s->offsx += 3;
            if (s->offsx > 0) {
                s->bgx   += s->offsx;
                s->offsx  = 0;
            }
        } else if (s->bgx < 1600) {
            s->bgx += 3;
        } else {
            s->state = 0;
        }
    }

    if (s->state != 3) {
        s->count++;
        if (s->count > 4) {
            s->frame = (s->frame + 1) % 8;
            s->count = 0;
        }
    } else {
        s->frame = 7;  // standing still at the tree
    }
}

static void draw_flakes(santasrun_t const* s, pax_buf_t* fb, santasrun_assets_t const* assets, bool foreground,
                        int* job) {
    for (int i = 0; i < SANTASRUN_FLAKES; i++) {
        santasrun_flake_t const* f = &s->flake[i];
        if ((f->type < 2) != foreground) {
            continue;  // foreground flakes are type 0/1, background 2..4
        }
        int const size = (f->type < 2) ? FLAKE_NEAR : FLAKE_FAR;

        int x = f->x - s->bgx;  // world -> screen
        if (x < 0) {
            x += SANTASRUN_WORLD_W;
        }
        if (x <= -size || x >= SANTASRUN_VIEW_W) {
            continue;  // fully off-screen (the original culled at -64/650)
        }
        ppa_queue_blend_key(fb, (uint32_t)(*job)++, &assets->flake[f->type], f->step * size, 0, size, size, x, f->y,
                            assets->key_lo, assets->key_hi);
    }
}

static void draw_santa(santasrun_t const* s, pax_buf_t* fb, santasrun_assets_t const* assets, int* job) {
    ppa_queue_blend_key(fb, (uint32_t)(*job)++, &assets->santa, s->frame * SANTA_W, s->dir * SANTA_H, SANTA_W, SANTA_H,
                        SANTA_X + s->offsx, SANTA_Y, assets->key_lo, assets->key_hi);
}

// One (or two) blits of the pre-rendered tree strip, no per-tree maths.
//
// The original walked screen columns i = -400..799 and drew whatever tree its
// trees[] array listed at world = bgx + i, at screen x = i. So screen column
// x always shows world column bgx + x -- which is exactly a window of the
// strip, since the strip IS the world laid out in image pixels. Trees that
// hang off either edge are inside that window already (their visible part is
// in it, and a tree that crosses the world's wrap point was seam-wrapped into
// the strip while loading), so nothing can pop in or out at an edge.
//
// Cost is one fixed 800x400 RGB565 blend per frame regardless of how many
// trees are on screen -- the old per-tree loop moved ~7x the bytes and its
// speed depended on the tree count.
static void draw_trees(santasrun_t const* s, pax_buf_t* fb, santasrun_assets_t const* assets, int* job) {
    int bgx = s->bgx % SANTASRUN_WORLD_W;
    if (bgx < 0) {
        bgx += SANTASRUN_WORLD_W;  // keep the window in the strip even if bgx went odd
    }

    int const first = SANTASRUN_MIN(SANTASRUN_VIEW_W, SANTASRUN_WORLD_W - bgx);
    ppa_queue_blend_key(fb, (uint32_t)(*job)++, &assets->tree_strip, bgx, 0, first, SANTASRUN_STRIP_H, 0,
                        SANTASRUN_TREE_Y, assets->key_lo, assets->key_hi);

    int const rest = SANTASRUN_VIEW_W - first;  // wrapped past the world's end
    if (rest > 0) {
        ppa_queue_blend_key(fb, (uint32_t)(*job)++, &assets->tree_strip, 0, 0, rest, SANTASRUN_STRIP_H, first,
                            SANTASRUN_TREE_Y, assets->key_lo, assets->key_hi);
    }
}

int santasrun_draw(santasrun_t const* s, pax_buf_t* fb, santasrun_assets_t const* assets) {
    int job = 0;

    // Backdrop, then the far flakes on top of it. Painting only the
    // backdrop down to the first ground band saves 60 rows of filling;
    // the bands below cover everything anyway.
    ppa_queue_fill(fb, (uint32_t)job++, 0, GROUND_1_TOP, GROUND_GRAY);
    draw_flakes(s, fb, assets, false, &job);

    // Ground: three bands, exactly where the original's quads were.
    ppa_queue_fill(fb, (uint32_t)job++, GROUND_1_TOP, GROUND_2_TOP - GROUND_1_TOP, GROUND_1_COL);
    ppa_queue_fill(fb, (uint32_t)job++, GROUND_2_TOP, GROUND_3_TOP - GROUND_2_TOP, GROUND_2_COL);
    ppa_queue_fill(fb, (uint32_t)job++, GROUND_3_TOP, SANTASRUN_VIEW_H - GROUND_3_TOP, GROUND_3_COL);

    // Yellow snow while Santa is standing at the tree
    if (s->state == 3 && s->clock > 150 && s->clock < 500) {
        ppa_queue_blend_key(fb, (uint32_t)job++, &assets->yellow, s->yellowframe * YELLOW_W, 0, YELLOW_W, YELLOW_H,
                            YELLOW_X, YELLOW_Y, assets->key_lo, assets->key_hi);
    }

    if (s->state >= 2) {
        draw_santa(s, fb, assets, &job);  // behind the trees while at the tree
    }
    draw_trees(s, fb, assets, &job);
    if (s->state < 2) {
        draw_santa(s, fb, assets, &job);  // in front while walking
    }

    // Foreground flakes last, over everything.
    draw_flakes(s, fb, assets, true, &job);

    return job > 0 ? job - 1 : -1;
}
