#pragma once
// =====================================================================
//  Santa's Run  --  santasrun.h
//  The demo: a scrolling snow scene (trees, walking Santa, 120 falling
//  snowflakes, a yellow-snow detour) driven by a state machine, ported
//  from the 2012 JavaScript demo.
//
//  The original drew on a 640x480 canvas; the world is 3000 px wide and
//  scrolls by bgx. Only the viewport got wider (800x480, the Tanmatsu's
//  native resolution), which is why the flake culling uses SANTASRUN_VIEW_W
//  instead of the old 640. Trees are not placed per frame any more: all 14 of
//  them are pre-composited into one world-wide strip (see assets.h) and a
//  frame blits the visible window of that strip.
//
//  Rendering is a fixed sequence of colour-keyed PPA jobs: one backdrop band,
//  the far snowflakes, the three ground bands, the yellow-snow overlay, Santa,
//  the tree strip, Santa again (in front when he is in the foreground) and the
//  near snowflakes -- the same order the canvas used, so overlaps look
//  identical.
// =====================================================================

#include <stdbool.h>
#include <stdint.h>
#include "assets.h"
#include "pax_gfx.h"

#define SANTASRUN_VIEW_W  800  // logical (rotated) screen size
#define SANTASRUN_VIEW_H  480
#define SANTASRUN_WORLD_W 3000  // fullWidth in the original
#define SANTASRUN_FLAKES  120   // maxFlocke

#define SANTASRUN_MIN(a, b) ((a) < (b) ? (a) : (b))

#define SANTASRUN_TREE_Y 80  // trees are 400 tall, so their feet land on y=480

// Ground bands, bottom-up as the original painted them. assets.c uses the very
// same values as the backdrop it pre-blends the trees' semi-transparent edge
// pixels with, so a pre-rendered tree edge matches what the canvas composited.
#define GROUND_GRAY  0xffa0a0a0u  // the fill('#a0a0a0') backdrop
#define GROUND_1_TOP 420
#define GROUND_1_COL 0xffb0b0b0u  // quad 420..425
#define GROUND_2_TOP 425
#define GROUND_2_COL 0xffc0c0c0u  // quad 425..430
#define GROUND_3_TOP 430
#define GROUND_3_COL 0xffffffffu  // quad 430..480 (the white snow)

typedef struct {
    int x, y, vx, vy;
    int step;  // animation frame 0..59 within the flake sheet
    int type;  // 0,1 = foreground 64x64 flakes; 2..4 = background 32x32
} santasrun_flake_t;

typedef struct {
    // Scene scroll
    int bgx;

    // Santa state machine:
    //  0 normal walk, 1 walk right to the tree, 2 walk left back,
    //  3 yellow snow, 4 walk away from the tree
    int state;
    int frame;        // 0..7 within the santa sheet
    int count;        // ticks between frame changes
    int dir;          // sheet row: 0 = facing right, 1 = facing left
    int offsx;        // santa's offset from his normal screen position
    int clock;        // ticks spent in state 3
    int yellowcount;  // how many walks until the yellow-snow gag triggers
    int yellowframe;  // 0..6 within the yellow sheet

    santasrun_flake_t flake[SANTASRUN_FLAKES];
    uint32_t          rng;
} santasrun_t;

void santasrun_init(santasrun_t* s);

// One tick of physics + state machine (what the original did per
// requestAnimationFrame callback, before it painted).
void santasrun_step(santasrun_t* s);

// Submit the frame as PPA jobs with ids 0, 1, 2, ... and return the last
// id. Everything is clipped to the viewport by ppa_queue; sprites that
// are fully off-screen are skipped instead of submitted.
int santasrun_draw(santasrun_t const* s, pax_buf_t* fb, santasrun_assets_t const* assets);
