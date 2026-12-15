#pragma once
// =====================================================================
//  Santa's Run  --  assets.h
// ---------------------------------------------------------------------
//  Every artwork file is decoded ONCE, at startup, and converted into
//  ready-to-blit PPA layer caches in PSRAM. A frame is then nothing but
//  PPA block copies: no PNG decoding, no colour conversion, no per-pixel
//  CPU work at all.
//
//  Format: everything is stored as PAX_BUF_16_565RGB -- the same format as
//  the framebuffer -- because a 16-bit source halves the bytes the PPA has
//  to drag through PSRAM per blit. RGB565 has no alpha channel, so
//  transparency is a COLOUR KEY: one agreed 565 value (assets.c picks one
//  that no artwork uses and guarantees it, see santasrun_assets_t::key565)
//  that ppa_queue_blend_key() makes transparent.
//
//  The tree row is pre-rendered: the original painted 6 tree images at 14
//  fixed world positions, so all 14 placements are composited ONCE into a
//  single 3000x400 strip (3000 = the world width). Per frame, only the
//  800x400 window of that strip that is currently visible gets blended,
//  which costs the same no matter how many trees happen to be on screen,
//  and a tree can never "blink" when it crosses an edge -- the strip wraps
//  exactly like the world does.
//
//  The files on disk are UPRIGHT (normal orientation, easy to edit on a
//  computer). The Tanmatsu panel is used rotated, so each image is rotated
//  once, here, while loading: the layer's raw memory is stored already
//  rotated and its pax_buf_t carries the matching orientation, which means
//  the PPA never has to rotate anything (rotation_angle stays 0) and all
//  drawing code can keep using logical, upright coordinates.
// =====================================================================

#include <stdbool.h>
#include <stdint.h>
#include "pax_gfx.h"
#include "ppa_queue.h"

#define SANTASRUN_FLAKE_COUNT 5     // flocke1..5.png: 2 x 60 frames of 64x64, 3 x 60 frames of 32x32
#define SANTASRUN_STRIP_W     3000  // pre-rendered tree row: one screen width of world
#define SANTASRUN_STRIP_H     400   // every tree image is 400 px tall

typedef struct {
    ppa_queue_layer_t flake[SANTASRUN_FLAKE_COUNT];
    ppa_queue_layer_t tree_strip;  // all trees, pre-composited, world-wrapped
    ppa_queue_layer_t santa;       // santa_all.png: 8 frames of 72x105, 2 rows (dir 0/1)
    ppa_queue_layer_t yellow;      // yellow.png: 7 frames of 100x105

    // The transparency key actually in use: key565 is the RGB565 value that
    // stands for "no artwork here", key_lo/key_hi the matching 0x00RRGGBB
    // window handed to ppa_queue_blend_key() (the window covers both ways
    // the PPA expands that 565 value to 8 bits per channel).
    uint16_t key565;
    uint32_t key_lo;
    uint32_t key_hi;
} santasrun_assets_t;

// Decode + convert + rotate every asset. `format`/`reversed`/`orientation`
// must match the framebuffer's (see main.c's setup_display) so blend jobs
// need no conversion or rotation. Only PAX_BUF_16_565RGB is accepted: the
// colour-keyed blend needs a 16-bit source.
// Returns false if any file is missing or a decode/allocation failed; the
// caller should then not start the demo. Layers that loaded stay allocated.
bool santasrun_assets_load(santasrun_assets_t* assets, pax_buf_type_t format, bool reversed,
                           pax_orientation_t orientation);

// Release all layer caches (only used if the app ever needs the PSRAM back).
void santasrun_assets_free(santasrun_assets_t* assets);
