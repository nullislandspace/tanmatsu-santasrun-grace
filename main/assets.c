// =====================================================================
//  Santa's Run  --  assets.c
//  One-shot PNG -> RGB565 (+ colour key) -> rotated PPA layer loading.
//  See assets.h for the reasoning; the short version is: convert once,
//  pre-compose the tree row once, and let every frame be pure PPA copies.
// =====================================================================

#include "assets.h"
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "graceloader.h"
#include "pax_codecs.h"
#include "pax_gfx.h"
#include "santasrun.h"  // SANTASRUN_TREE_Y + the ground band colours (= tree matte)

static char const TAG[]       = "assets";
static char const ASSET_DIR[] = "assets";

#define SANTASRUN_TREE_COUNT 6  // tree1..6.png; decoded only while building the strip

// A quarter turn needs the read/write loops tiled: an untiled transpose of a
// PSRAM buffer reads and writes strided by a whole row (hundreds of bytes)
// per pixel, which drags ~60 MB of cache lines through a layer. 64x64 tiles
// keep both the source window and the raw rows written per tile in cache.
#define TILE 64

// First transparency-key candidate: bright pink (255,0,255) -> 0b11111 000000 11111.
// finish_key() verifies against the artwork and picks another value if needed.
#define KEY_CANDIDATE 0xF81Fu

// 8 -> 5/6 bit round-to-nearest tables (a shift would truncate: 0xf7 would
// become 0xf0 instead of 0xf8, visibly darkening mid tones).
static uint8_t s_to5[256];
static uint8_t s_to6[256];

static uint16_t s_key = KEY_CANDIDATE;

// Which RGB565 values the artwork really contains (64 KiBitmap). Used pixels
// are tracked while writing, so the key can be proven collision-free instead
// of assumed. Only OPAQUE artwork pixels are marked; key values written as
// "transparent" are not evidence that the key is taken.
static uint64_t s_used[65536 / 64];

#define MAX_LAYERS (SANTASRUN_FLAKE_COUNT + 3)
static ppa_queue_layer_t* s_layers[MAX_LAYERS];  // every layer written, for the key repair
static int                s_layer_count;

// Backdrop the trees stand on, per strip row. A tree's handful of
// part-transparent edge pixels has to be pre-blended with the ground band
// they will land on -- there is no alpha channel left to do it per frame.
static uint8_t s_matte[SANTASRUN_STRIP_H];

static inline void mark_used(uint16_t v) {
    s_used[v >> 6] |= (uint64_t)1 << (v & 63);
}

static bool is_used(uint16_t v) {
    return (s_used[v >> 6] & ((uint64_t)1 << (v & 63))) != 0;
}

static inline uint16_t pack565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((uint16_t)s_to5[r] << 11) | ((uint16_t)s_to6[g] << 5) | s_to5[b]);
}

static void init_tables(void) {
    for (int v = 0; v < 256; v++) {
        s_to5[v] = (uint8_t)((v * 31 + 127) / 255);
        s_to6[v] = (uint8_t)((v * 63 + 127) / 255);
    }
    for (int y = 0; y < SANTASRUN_STRIP_H; y++) {
        int const screen_y = SANTASRUN_TREE_Y + y;  // trees are painted at TREE_Y
        uint32_t  band;
        if (screen_y < GROUND_1_TOP) {
            band = GROUND_GRAY;
        } else if (screen_y < GROUND_2_TOP) {
            band = GROUND_1_COL;
        } else if (screen_y < GROUND_3_TOP) {
            band = GROUND_2_COL;
        } else {
            band = GROUND_3_COL;
        }
        s_matte[y] = (uint8_t)((band >> 16) & 0xFF);  // all four bands are grays
    }
}

// Convert one source pixel and decide whether it gets drawn at all.  Returns
// false for transparent pixels, and the caller MUST then leave the destination
// pixel alone: transparency is an alpha test here, not "write the key value".
// Writing the key instead would stamp a transparent rectangle over whatever
// was painted into the layer earlier, which is exactly what makes overlapping
// trees erase each other.  (The layers start out fully key, see fill_key(), so
// untouched pixels are still transparent.)
//
// `dst` is the value currently in the layer, `matte` the transparency policy:
//   matte == false (flakes, santa, yellow): their alpha is binary except for
//     antialiasing fringes whose colour is near black, so a >=128 is opaque,
//     anything lighter is transparent.
//   matte == true (the tree strip): a == 0 is transparent, a == 255 opaque,
//     and the ~140 part-transparent pixels per tree are blended here, against
//     the tree already under them or against the ground band of that row.
// `strip_y` is only used by the matte path (there it is the row's position in
// the strip, because a tree's top edge sits at strip y 0).
// The 8-bit side of an RGB565 value, so a source pixel can be blended against
// the pixel that is already in the layer.
static inline void unpack565(uint16_t v, unsigned* r, unsigned* g, unsigned* b) {
    unsigned const r5 = (v >> 11) & 0x1F;
    unsigned const g6 = (v >> 5) & 0x3F;
    unsigned const b5 = v & 0x1F;
    *r                = (r5 << 3) | (r5 >> 2);
    *g                = (g6 << 2) | (g6 >> 4);
    *b                = (b5 << 3) | (b5 >> 2);
}

static bool conv_px(uint32_t argb, uint16_t dst, int strip_y, bool matte, uint16_t* out) {
    unsigned const a = (argb >> 24) & 0xFF;

    if (!matte) {
        if (a < 128) {
            return false;
        }
    } else if (a == 0) {
        return false;
    }

    unsigned r = (argb >> 16) & 0xFF;
    unsigned g = (argb >> 8) & 0xFF;
    unsigned b = argb & 0xFF;

    if (matte && a != 255) {
        // Blend the antialiased fringe with what is really under it: another
        // tree where one was painted here already, the ground band otherwise.
        unsigned br, bg, bb;
        if (dst != s_key) {
            unpack565(dst, &br, &bg, &bb);
        } else {
            br = bg = bb = s_matte[strip_y];
        }
        unsigned const ib = 255 - a;
        r                 = (r * a + br * ib + 127) / 255;
        g                 = (g * a + bg * ib + 127) / 255;
        b                 = (b * a + bb * ib + 127) / 255;
    }

    uint16_t const v = pack565((uint8_t)r, (uint8_t)g, (uint8_t)b);
    mark_used(v);
    *out = v;
    return true;
}

// A decoded, upright ARGB8888 image (what the PNG decoder produces).
typedef struct {
    uint32_t const* px;
    int             w, h;
} src_img_t;

// Paint [sx0,sx0+sw) x [sy0,sy0+sh) of an upright source image into the
// layer's logical rect at (dx0,dy0), converting to RGB565+key and storing it
// in the layer's raw (already-rotated) order: under PAX_O_ROT_CW PAX maps
// logical (lx,ly) -> raw (log_h-1-ly, lx), so the raw row for logical column
// lx starts at lx*log_h and this loop walks it backwards.
static bool blit_converted(ppa_queue_layer_t* dst, src_img_t const* src, int sx0, int sy0, int sw, int sh, int dx0,
                           int dy0, bool matte) {
    pax_buf_t const* db    = &dst->buf;
    int const        log_w = pax_buf_get_width(db);
    int const        log_h = pax_buf_get_height(db);
    bool const       rot   = (pax_buf_get_orientation(db) == PAX_O_ROT_CW);

    if (dx0 < 0 || dy0 < 0 || sw <= 0 || sh <= 0 || sx0 < 0 || sy0 < 0 || sx0 + sw > src->w || sy0 + sh > src->h ||
        dx0 + sw > log_w || dy0 + sh > log_h) {
        ESP_LOGE(TAG, "blit src(%d,%d %dx%d) -> dst(%d,%d %dx%d) out of a %dx%d layer", sx0, sy0, sw, sh, dx0, dy0, sw,
                 sh, log_w, log_h);
        return false;
    }

    uint16_t* raw = (uint16_t*)dst->pixels;

    for (int ty0 = 0; ty0 < sh; ty0 += TILE) {
        int const th = SANTASRUN_MIN(TILE, sh - ty0);
        for (int tx0 = 0; tx0 < sw; tx0 += TILE) {
            int const tw = SANTASRUN_MIN(TILE, sw - tx0);

            if (rot) {
                for (int x = 0; x < tw; x++) {
                    int const sx  = sx0 + tx0 + x;
                    uint16_t* row = raw + (size_t)(dx0 + tx0 + x) * log_h;
                    int       col = log_h - 1 - (dy0 + ty0);  // descending: contiguous
                    for (int y = 0; y < th; y++, col--) {
                        uint16_t v;
                        if (conv_px(src->px[(size_t)(sy0 + ty0 + y) * src->w + sx], row[col], dy0 + ty0 + y, matte,
                                    &v)) {
                            row[col] = v;
                        }
                    }
                }
            } else {
                for (int y = 0; y < th; y++) {
                    int const       dy  = dy0 + ty0 + y;
                    uint32_t const* sp  = src->px + (size_t)(sy0 + ty0 + y) * src->w + sx0 + tx0;
                    uint16_t*       row = raw + (size_t)dy * log_w + dx0 + tx0;
                    for (int x = 0; x < tw; x++) {
                        uint16_t v;
                        if (conv_px(sp[x], row[x], dy, matte, &v)) {
                            row[x] = v;
                        }
                    }
                }
            }
        }
    }
    return true;
}

// Start a layer off fully transparent (every pixel = the key). Allocated PSRAM
// is not zeroed, and "0" is a perfectly legal artwork colour, so this cannot
// be a memset.
static void fill_key(ppa_queue_layer_t* layer) {
    uint16_t*    raw = (uint16_t*)layer->pixels;
    size_t const n   = (size_t)pax_buf_get_width_raw(&layer->buf) * pax_buf_get_height_raw(&layer->buf);
    for (size_t i = 0; i < n; i++) {
        raw[i] = s_key;
    }
}

static bool alloc_layer(ppa_queue_layer_t* out, int log_w, int log_h, pax_buf_type_t format, bool reversed,
                        pax_orientation_t orientation) {
    if (!ppa_queue_layer_alloc(out, log_w, log_h, format, reversed, orientation)) {
        return false;
    }
    if (s_layer_count < MAX_LAYERS) {
        s_layers[s_layer_count++] = out;
    } else {
        ESP_LOGW(TAG, "layer registry full; key repair would miss one layer");
    }
    fill_key(out);
    return true;
}

// Decode a PNG into an upright ARGB8888 buffer. flags 0 => the decoder
// allocates its own buffer and writes pixels with pax_set_pixel (not the
// alpha-merging pax_merge_pixel), so the PNG's own alpha -- including a tRNS
// palette alpha -- is preserved exactly.
static bool decode_upright(pax_buf_t* out, char const* file) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s/%s", graceloader_get_install_basepath(), ASSET_DIR, file);

    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "Cannot open %s", path);
        return false;
    }

    *out = (pax_buf_t){0};
    if (!pax_decode_png_fd(out, f, PAX_BUF_32_8888ARGB, 0)) {
        ESP_LOGE(TAG, "PNG decode failed: %s", path);
        fclose(f);
        return false;
    }
    fclose(f);

    // The conversion below reads the decoded words as native 0xAARRGGBB.
    // Endianness-swapped or rotated buffers would break that assumption
    // silently, so refuse them loudly instead.
    if (pax_buf_get_type(out) != PAX_BUF_32_8888ARGB || out->reverse_endianness ||
        pax_buf_get_orientation(out) != PAX_O_UPRIGHT) {
        ESP_LOGE(TAG, "decoder gave an unexpected buffer for %s", file);
        pax_buf_destroy(out);
        return false;
    }
    if (pax_buf_get_width(out) <= 0 || pax_buf_get_height(out) <= 0) {
        ESP_LOGE(TAG, "bad image dims %dx%d: %s", pax_buf_get_width(out), pax_buf_get_height(out), file);
        pax_buf_destroy(out);
        return false;
    }
    return true;
}

// One sprite sheet (flakes / santa / yellow): decode, allocate a same-size
// RGB565 layer, convert into it.
static bool load_sprite_layer(ppa_queue_layer_t* out, char const* file, pax_buf_type_t format, bool reversed,
                              pax_orientation_t orientation) {
    pax_buf_t src = {0};
    if (!decode_upright(&src, file)) {
        return false;
    }

    int const w = pax_buf_get_width(&src);
    int const h = pax_buf_get_height(&src);
    if (!alloc_layer(out, w, h, format, reversed, orientation)) {
        pax_buf_destroy(&src);
        return false;
    }

    src_img_t img = {(uint32_t const*)pax_buf_get_pixels_rw(&src), w, h};
    bool      ok  = blit_converted(out, &img, 0, 0, w, h, 0, 0, false);

    pax_buf_destroy(&src);
    if (!ok) {
        ppa_queue_layer_free(out);
        return false;
    }

    ppa_queue_layer_flush(out);
    ESP_LOGI(TAG, "%s %dx%d -> RGB565 %u B (%u KB SPIRAM free)", file, w, h, (unsigned)out->size,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    return true;
}

// The original's trees[] array: 6 tree images at 14 fixed world positions
// (world is 3000 wide). Living here means the strip is the only thing the
// renderer has to know about.
typedef struct {
    int pos;
    int type;  // 0..5 == tree1..6.png
} tree_slot_t;

static tree_slot_t const TREES[] = {
    {0, 1},    {200, 3},  {300, 4},  {500, 1},  {700, 1},  {900, 3},  {1000, 2},
    {1150, 2}, {1500, 0}, {2000, 4}, {2200, 3}, {2300, 4}, {2500, 5}, {2700, 4},
};

// Pre-compose all 14 placements into the strip, in ascending world position.
//
// Order matters: the original walked the screen columns left to right and drew
// each tree it found there, so in an overlap the tree further right wins.
// Screen order is world order rotated by bgx, and because no tree straddles the
// strip's wrap (the rightmost one starts at 2700 and is 289 wide, ending at
// 2989) that rotation never reorders a pair that actually overlaps.  So one
// composite pass in world order is correct for every scroll position.
//
// Transparency is handled by blit_converted(): only non-transparent pixels are
// written, so a tree keeps whatever was already painted behind it.
static bool build_tree_strip(santasrun_assets_t* assets, pax_buf_type_t format, bool reversed,
                             pax_orientation_t orientation) {
    ppa_queue_layer_t* strip = &assets->tree_strip;
    size_t const       count = sizeof(TREES) / sizeof(TREES[0]);

    for (size_t t = 1; t < count; t++) {
        if (TREES[t].pos <= TREES[t - 1].pos) {
            ESP_LOGE(TAG, "TREES must be sorted by ascending world position");
            return false;
        }
    }

    if (!alloc_layer(strip, SANTASRUN_STRIP_W, SANTASRUN_STRIP_H, format, reversed, orientation)) {
        return false;
    }

    // Decoding follows the painting order, so only one tree is decoded at a
    // time (~0.5 MB); consecutive placements of the same tree reuse it.  Load
    // time is not the point here -- one frame is a fixed-size PPA blit.
    pax_buf_t       src       = {0};
    uint32_t const* px        = NULL;
    bool            have      = false;
    int             have_type = -1;
    int             w         = 0;
    int             h         = 0;

    for (size_t t = 0; t < count; t++) {
        int const type = TREES[t].type;
        if (!have || have_type != type) {
            if (have) {
                pax_buf_destroy(&src);
                have = false;
            }

            char file[32];
            snprintf(file, sizeof(file), "tree%d.png", type + 1);
            if (!decode_upright(&src, file)) {
                return false;
            }

            w = pax_buf_get_width(&src);
            h = pax_buf_get_height(&src);
            if (h != SANTASRUN_STRIP_H) {
                ESP_LOGE(TAG, "%s is %d tall, strip is %d", file, h, SANTASRUN_STRIP_H);
                pax_buf_destroy(&src);
                return false;
            }
            px        = (uint32_t const*)pax_buf_get_pixels_rw(&src);
            have      = true;
            have_type = type;
        }

        src_img_t img  = {px, w, h};
        int const pos  = TREES[t].pos;
        int const over = pos + w - SANTASRUN_STRIP_W;
        bool      ok;

        if (over <= 0) {
            ok = blit_converted(strip, &img, 0, 0, w, h, pos, 0, true);
        } else {
            // Tail of the tree lives on the left side of the world, because
            // the world wraps -- the strip has that baked into its pixels, so
            // a per-frame blit can never lose a tree at an edge.
            int const head = w - over;
            ok             = blit_converted(strip, &img, 0, 0, head, h, pos, 0, true) &&
                             blit_converted(strip, &img, head, 0, over, h, 0, 0, true);
        }

        if (!ok) {
            pax_buf_destroy(&src);
            return false;
        }
    }
    if (have) {
        pax_buf_destroy(&src);
    }

    ppa_queue_layer_flush(strip);
    ESP_LOGI(TAG, "tree strip %dx%d -> RGB565 %u B (%u KB SPIRAM free)", SANTASRUN_STRIP_W, SANTASRUN_STRIP_H,
             (unsigned)strip->size, (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    return true;
}

// Prove the key is collision-free. If the artwork does use it, take the first
// free RGB565 value and repaint every layer's key pixels. Cheap (one pass per
// layer) and done once, so the renderer never has to worry about a tree pixel
// that happens to be the transparent colour.
static bool finish_key(void) {
    if (!is_used(s_key)) {
        return true;
    }

    uint16_t const old   = s_key;
    uint16_t       fresh = 0;
    bool           found = false;
    for (;;) {
        if (!is_used(fresh)) {
            found = true;
            break;
        }
        if (fresh == 0xFFFF) {
            break;  // every value is taken
        }
        fresh++;
    }
    if (!found) {
        ESP_LOGE(TAG, "artwork uses every RGB565 value; no transparency key left");
        return false;
    }

    int repaired = 0;
    for (int i = 0; i < s_layer_count; i++) {
        uint16_t*    raw = (uint16_t*)s_layers[i]->pixels;
        size_t const n   = (size_t)pax_buf_get_width_raw(&s_layers[i]->buf) * pax_buf_get_height_raw(&s_layers[i]->buf);
        for (size_t p = 0; p < n; p++) {
            if (raw[p] == old) {
                raw[p] = fresh;
                repaired++;
            }
        }
        ppa_queue_layer_flush(s_layers[i]);
    }

    ESP_LOGW(TAG, "artwork used key 0x%04X; switched to 0x%04X (%d pixels moved)", (unsigned)old, (unsigned)fresh,
             repaired);
    s_key = fresh;
    return true;
}

// RGB565 -> the RGB888 window the PPA tests against. The panel expands a 565
// channel to 8 bits either by shifting (r5<<3) or by replicating the top bits
// ((r5<<3)|(r5>>2)); the window covers both, and it is at most 7/3/7 wide, so
// no *other* 565 value can ever land in it.
static void key_window(uint16_t k, uint32_t* lo, uint32_t* hi) {
    unsigned const r5 = (k >> 11) & 0x1F;
    unsigned const g6 = (k >> 5) & 0x3F;
    unsigned const b5 = k & 0x1F;

    *lo = ((r5 << 3) << 16) | ((g6 << 2) << 8) | (b5 << 3);
    *hi = (((r5 << 3) | (r5 >> 2)) << 16) | (((g6 << 2) | (g6 >> 4)) << 8) | (((b5 << 3) | (b5 >> 2)) << 0);
}

bool santasrun_assets_load(santasrun_assets_t* assets, pax_buf_type_t format, bool reversed,
                           pax_orientation_t orientation) {
    if (assets == NULL) {
        return false;
    }
    if (format != PAX_BUF_16_565RGB) {
        ESP_LOGE(TAG, "artwork cache needs an RGB565 framebuffer, format %d", (int)format);
        return false;
    }

    memset(assets, 0, sizeof(*assets));
    memset(s_used, 0, sizeof(s_used));
    memset(s_layers, 0, sizeof(s_layers));
    s_layer_count = 0;
    s_key         = KEY_CANDIDATE;
    init_tables();

    char const* flake_files[SANTASRUN_FLAKE_COUNT] = {"flocke1.png", "flocke2.png", "flocke3.png", "flocke4.png",
                                                      "flocke5.png"};

    bool ok = true;
    for (int i = 0; i < SANTASRUN_FLAKE_COUNT && ok; i++) {
        ok = load_sprite_layer(&assets->flake[i], flake_files[i], format, reversed, orientation);
    }
    if (ok) {
        ok = load_sprite_layer(&assets->santa, "santa_all.png", format, reversed, orientation);
    }
    if (ok) {
        ok = load_sprite_layer(&assets->yellow, "yellow.png", format, reversed, orientation);
    }
    if (ok) {
        ok = build_tree_strip(assets, format, reversed, orientation);
    }
    if (ok) {
        ok = finish_key();
    }

    assets->key565 = s_key;
    key_window(s_key, &assets->key_lo, &assets->key_hi);
    ESP_LOGI(TAG, "transparency key 0x%04X -> window %06X..%06X", (unsigned)assets->key565, (unsigned)assets->key_lo,
             (unsigned)assets->key_hi);

    if (!ok) {
        ESP_LOGE(TAG, "Asset load failed");
    }
    return ok;
}

void santasrun_assets_free(santasrun_assets_t* assets) {
    if (assets == NULL) {
        return;
    }
    for (int i = 0; i < SANTASRUN_FLAKE_COUNT; i++) {
        ppa_queue_layer_free(&assets->flake[i]);
    }
    ppa_queue_layer_free(&assets->tree_strip);
    ppa_queue_layer_free(&assets->santa);
    ppa_queue_layer_free(&assets->yellow);
    memset(assets, 0, sizeof(*assets));
}
