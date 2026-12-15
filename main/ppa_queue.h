#pragma once
// =====================================================================
//  Santa's Run  --  ppa_queue.h
// ---------------------------------------------------------------------
//  Ordered PPA (Pixel-Processing-Accelerator) job queue for the
//  ESP32-P4. Adapted from SynthEngine3D's se_ppa helper (MIT licensed,
//  https://github.com/nullislandspace/synthengine3D) and retargeted at
//  this app, which only ever composites fixed artwork onto the screen:
//  band helpers became sprite-sized rectangles and every composite is a
//  colour-keyed BLEND of an RGB565 layer over the RGB565 framebuffer
//  (transparent artwork pixels are one agreed colour, not an alpha
//  channel: a 16-bit source halves the PSRAM traffic per blit), and
//  clipping a sprite to the screen (which every half-off-edge flake
//  needs) moved from the caller into the module.
//
//    * client lifecycle      -- one FILL and one BLEND client, registered
//                               once (the driver ties a client to one op type);
//    * an ordered job queue   -- submits are non-blocking ENQUEUE calls. A
//                               dedicated pump task drains the queue and
//                               submits to the hardware ONE op at a time in
//                               submission order, so execution order ==
//                               submission order ACROSS op types, with no
//                               cross-client races and no caller-managed
//                               waits between ops. (Submission runs in the
//                               pump's task context; the completion ISR only
//                               signals it -- never the unsafe ISR submit.)
//    * the orientation maths  -- logical screen rects -> raw PPA picture
//                               blocks, so callers think in logical
//                               coordinates regardless of display rotation;
//    * PSRAM layer caches      -- cache-line-aligned allocation + the
//                               one-shot C2M flush PPA's DMA needs;
//    * screen clipping         -- a sprite rect partly off the screen is
//                               trimmed here, so callers can hand over the
//                               unclipped position.
//
//  JOB IDS & COMPLETION: each submit carries a caller-assigned `job_id`
//  (the second argument). The pump posts every finished job's id to a
//  completion queue; ppa_queue_wait_job(id) blocks, draining that queue, until
//  `id` is reached -- and because execution is in submission order, when
//  `id` is reached everything submitted before it is done too. IDs are the
//  caller's to scheme; restarting them at 0 each frame is fine as long as
//  the frame drains its jobs (waiting for the last one does that). Typical
//  use: submit a batch with ids 0,1,2..., do CPU work in parallel, then
//  ppa_queue_wait_job(last) before touching the result.
//
//  What stays with the CALLER: the artwork drawn into the layers, and
//  which CPU work overlaps the hardware (enqueue a batch, do CPU work,
//  wait for the id you need).
//
//  THREADING: single producer. All submits + waits must come from one task
//  (the render task). The pump task and the completion ISR are internal.
//
//  Tunables (overridable at build time): PPA_QUEUE_DEPTH (pump
//  submit/done queue depth = max un-drained jobs), PPA_QUEUE_CLIENT_DEPTH
//  (per-client driver depth; 1 suffices under the pump), PPA_QUEUE_TASK_*
//  (pump priority / stack / core), PPA_QUEUE_CACHE_LINE (PSRAM line for
//  aligned alloc / msync).
//
//  AVAILABILITY: ESP32-P4 (PPA peripheral) only. Orientation support:
//  PAX_O_UPRIGHT and PAX_O_ROT_CW (the Tanmatsu's panel) are implemented
//  and verified; other orientations are refused (logged) until a port
//  adds and tests their block maths -- a submit just returns false rather
//  than blit to the wrong place.
// =====================================================================

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "pax_gfx.h"  // pax_buf_t, pax_buf_type_t, pax_orientation_t

// Tunables. A frame of this demo is ~130 sprite/fill jobs, so the pump
// queues are sized for a whole frame of un-drained submits.
#ifndef PPA_QUEUE_DEPTH
#define PPA_QUEUE_DEPTH 160
#endif
#ifndef PPA_QUEUE_CLIENT_DEPTH
#define PPA_QUEUE_CLIENT_DEPTH 1
#endif
#ifndef PPA_QUEUE_TASK_PRIO
#define PPA_QUEUE_TASK_PRIO (configMAX_PRIORITIES - 3)
#endif
#ifndef PPA_QUEUE_TASK_STACK
#define PPA_QUEUE_TASK_STACK 4096  // bytes -- ESP-IDF takes bytes, not words
#endif
#ifndef PPA_QUEUE_TASK_CORE
#define PPA_QUEUE_TASK_CORE 1
#endif
#ifndef PPA_QUEUE_CACHE_LINE
#define PPA_QUEUE_CACHE_LINE 128
#endif

// A pre-rendered source layer living in cache-line-aligned PSRAM, wrapped
// in a pax_buf_t so you draw into it with the normal PAX calls. Treat the
// fields as read-only except `buf`, which you draw into. Zero-initialise
// before ppa_queue_layer_alloc() (`= {0}`); a zeroed layer is safe to free.
typedef struct {
    pax_buf_t buf;     // draw artwork here, then ppa_queue_layer_flush()
    void*     pixels;  // PSRAM backing store (aligned to PPA_QUEUE_CACHE_LINE)
    size_t    size;    // allocation size in bytes (rounded up to a line)
} ppa_queue_layer_t;

// Bring up the compositor: register the FILL / SRM / BLEND clients and the
// shared completion semaphore. Idempotent (returns true if already up).
// Returns false (logged) on failure, after which every submit is a no-op
// returning false -- a failed PPA init degrades to "no backdrop", never a
// crash. Call once, from on_init().
bool ppa_queue_init(void);

// Allocate a layer cache of `log_w` x `log_h` *logical* pixels in the
// given PAX pixel format / endianness / orientation (match the framebuffer
// you will blit it onto, via se_display_info()). The engine sizes the raw
// backing store for the orientation, aligns it to PPA_QUEUE_CACHE_LINE, and
// pax_buf_init()s `layer->buf` over it. Draw your artwork into `layer->buf`
// with logical coordinates, then call ppa_queue_layer_flush() once. Returns
// false (logged) on allocation failure (layer left zeroed). The PSRAM is
// never freed implicitly -- call ppa_queue_layer_free() if you must reclaim it.
bool ppa_queue_layer_alloc(ppa_queue_layer_t* layer, int log_w, int log_h, pax_buf_type_t format, bool reversed,
                           pax_orientation_t orientation);

// Flush a layer's pixels from CPU cache out to PSRAM (cache-to-memory) so
// the PPA's DMA reads the finished artwork. Call once after drawing; the
// caches are static thereafter, so it is not a per-frame cost. No-op on a
// layer that failed to allocate.
void ppa_queue_layer_flush(ppa_queue_layer_t* layer);

// Free a layer's PSRAM and tear down its pax_buf_t. Safe on a zeroed or
// failed layer (no-op). Most apps never call this (layers live for the
// whole session).
void ppa_queue_layer_free(ppa_queue_layer_t* layer);

// --- Per-frame submits ------------------------------------------------
// All are NON-BLOCKING: they build + validate the op, ENQUEUE it for the
// pump, and return. The pump runs queued jobs in submission order, one at a
// time. `job_id` (second arg) is a caller-assigned label you later pass to
// ppa_queue_wait_job(). Geometry + orientation are read from the pax_buf args.
// Each returns:
//   true  -- enqueued (in flight).
//   false -- REFUSED, nothing queued: the submit queue is full
//            (PPA_QUEUE_DEPTH un-drained jobs -- wait for some and retry),
//            or the orientation/band is unsupported / out of bounds, or PPA
//            is not initialised. All paths are logged. Do NOT wait_job() on
//            an id whose submit returned false (it will time out).

// FILL the band [y_top, y_top + h) of `fb` with `argb` (0xAARRGGBB; alpha
// is ignored for RGB565 targets).
bool ppa_queue_fill(pax_buf_t* fb, uint32_t job_id, int y_top, int h, uint32_t argb);

// For a layer the CPU draws into every frame and the PPA reads (and may
// also fill): write the CPU's pixels back to PSRAM AND drop them from the
// cache, so the PPA reads the finished frame and the CPU's next frame
// starts from what is in memory, not from stale cache lines. Call after
// drawing, before the PPA job that reads the layer.
void ppa_queue_layer_sync(ppa_queue_layer_t* layer);

// After a PPA job wrote `buf` (and was waited for), drop `buf` from the
// CPU's cache, so what the CPU reads next (a screenshot, an encoder) is
// what the PPA wrote.
void ppa_queue_buf_invalidate(pax_buf_t* buf);

// BLEND a w×h logical sub-rectangle of `layer` over `fb` at (dst_x,dst_y),
// compositing by COLOUR KEY instead of alpha: `layer` and `fb` are both
// PAX_BUF_16_565RGB (same orientation). A layer pixel whose PPA-expanded
// RGB888 value falls in the inclusive window [ck_lo, ck_hi] (each
// 0x00RRGGBB) is transparent -- `fb` shows through there -- and every other
// layer pixel is copied over `fb` opaquely. That is why the key colour has
// to be one the artwork never uses: the key window is at most 7/3/7 wide
// per channel, so no neighbouring 565 value can fall into it and "unused"
// really is sufficient. The demo's artwork is converted to this format once
// at load (see assets.c), which halves the bytes per blit compared to an
// ARGB8888 source.
//
// Clipped exactly like the old sprite blit: a rect that sticks out over a
// screen edge is trimmed here (pass the unclipped rect), a fully off-screen
// rect succeeds as a no-op, as does a non-positive w or h.
bool ppa_queue_blend_key(pax_buf_t* fb, uint32_t job_id, ppa_queue_layer_t const* layer, int src_x, int src_y, int w,
                         int h, int dst_x, int dst_y, uint32_t ck_lo, uint32_t ck_hi);

// --- Completion -------------------------------------------------------

// Block until the job with `job_id` has completed. Drains the completion
// queue up to and including `job_id`; since the pump runs jobs in submission
// order, everything submitted before `job_id` is also done on return.
// Guarded by a 50 ms per-op timeout (logged) so a wedged op can't hang the
// caller forever -- PPA ops are sub-millisecond, so a timeout means something
// is badly wrong.
void ppa_queue_wait_job(uint32_t job_id);

// Block until ALL submitted jobs have completed (drain to empty).
void ppa_queue_wait_all(void);

// Non-blocking: how many submitted jobs have not yet been drained by a
// ppa_queue_wait_* call.
int ppa_queue_pending(void);
