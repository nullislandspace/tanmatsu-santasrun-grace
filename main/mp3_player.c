// =====================================================================
//  Santa's Run  --  mp3_player.c
//  Decode loop + I2S pumping. The frame-refill/decode structure follows
//  SynthEngine3D's se_mp3 (MIT licensed, https://github.com/nullislandspace/synthengine3D),
//  simplified: a single looping file straight to the BSP's I2S channel,
//  so the blocking i2s_channel_write() is itself the pacing (it returns
//  when the DMA has taken the samples) and no ring buffer is needed.
// =====================================================================

#include "mp3_player.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "audio.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "graceloader.h"
#include "math.h"

// minimp3 (MIT, https://github.com/rrygoodlife/minimp3) vendored in
// main/internal/: scalar decode only, MP3 layer III only.
#define MINIMP3_NO_SIMD
#define MINIMP3_ONLY_MP3
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

static char const TAG[] = "mp3";

static i2s_chan_handle_t s_i2s         = NULL;
static volatile bool     s_player_open = false;

#define MP3_READ_BYTES   (16 * 1024)  // file read window
#define MP3_REFILL_BELOW (2 * 1024)   // refill when this much is left
#define MP3_MAX_FRAMES   (MINIMP3_MAX_SAMPLES_PER_FRAME / 2)
#define MP3_OUT_FRAMES   (MP3_MAX_FRAMES + 8)
#define MP3_TASK_STACK   (32 * 1024)  // bytes: minimp3's scratch lives on the stack
#define MP3_TASK_PRIO    (configMAX_PRIORITIES - 4)
#define MP3_TASK_CORE    1

typedef struct {
    mp3dec_t      dec;
    mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
} mp3_scratch_t;

// Q1 fixed-point-free linear resampler, one source frame at a time.
// step == 1.0 (the normal case: the file is already 44100 Hz) emits one
// output frame per input frame with no interpolation cost.
typedef struct {
    float   step;  // source frames consumed per output frame
    float   acc;   // how far past the stored frame the next output sits
    int16_t prev[2];
    bool    has_prev;
} rs_t;

static int16_t clamp16(float v) {
    if (v > 32767.0f) return 32767;
    if (v < -32768.0f) return -32768;
    return (int16_t)lrintf(v);
}

static int rs_feed(rs_t* rs, int16_t const* src, int frames, int16_t* dst, int dst_max) {
    int out = 0;
    for (int i = 0; i < frames && out < dst_max; i++) {
        int16_t cur[2] = {src[2 * i], src[2 * i + 1]};
        if (!rs->has_prev) {
            rs->prev[0]      = cur[0];
            rs->prev[1]      = cur[1];
            rs->has_prev     = true;
            dst[2 * out]     = cur[0];
            dst[2 * out + 1] = cur[1];
            out++;
            continue;
        }
        while (rs->acc < 1.0f && out < dst_max) {
            float const t    = rs->acc;
            dst[2 * out]     = clamp16(rs->prev[0] + t * (float)(cur[0] - rs->prev[0]));
            dst[2 * out + 1] = clamp16(rs->prev[1] + t * (float)(cur[1] - rs->prev[1]));
            out++;
            rs->acc += rs->step;
        }
        rs->acc     -= 1.0f;
        rs->prev[0]  = cur[0];
        rs->prev[1]  = cur[1];
    }
    return out;
}

static void* alloc_some(size_t bytes) {
    void* p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    }
    return p;
}

static void mp3_task(void* arg) {
    char const* file = (char const*)arg;
    FILE*       f    = NULL;

    uint8_t*          inbuf   = alloc_some(MP3_READ_BYTES);
    mp3_scratch_t*    scratch = alloc_some(sizeof(mp3_scratch_t));
    int16_t*          stereo  = alloc_some(MP3_MAX_FRAMES * 2 * sizeof(int16_t));
    int16_t*          outbuf  = alloc_some(MP3_OUT_FRAMES * 2 * sizeof(int16_t));
    i2s_chan_handle_t i2s     = s_i2s;

    if (inbuf == NULL || scratch == NULL || stereo == NULL || outbuf == NULL) {
        ESP_LOGE(TAG, "player buffers failed");
        goto done;
    }

    char path[256];
    snprintf(path, sizeof(path), "%s/assets/%s", graceloader_get_install_basepath(), file);
    f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "cannot open %s", path);
        goto done;
    }
    ESP_LOGI(TAG, "playing %s", path);

    memset(scratch, 0, sizeof(*scratch));
    rs_t rs       = {.step = 1.0f, .acc = 0.0f, .has_prev = false};
    int  src_rate = 0;

    int pos  = 0;  // decoded up to inbuf[pos]
    int fill = 0;  // valid bytes in inbuf

    for (;;) {
        // Keep the read window full: slide the undecoded tail down, top up.
        if (fill - pos < MP3_REFILL_BELOW) {
            if (pos > 0 && pos < fill) {
                memmove(inbuf, inbuf + pos, (size_t)(fill - pos));
            }
            fill -= pos;
            pos   = 0;

            size_t got  = fread(inbuf + fill, 1, (size_t)(MP3_READ_BYTES - fill), f);
            fill       += (int)got;
            if (got == 0) {
                // End of file: rewind and start the loop again (that is how
                // the original demo loops its <audio> element).
                ESP_LOGI(TAG, "loop");
                fseek(f, 0, SEEK_SET);
                fill = 0;
                memset(&scratch->dec, 0, sizeof(scratch->dec));
                continue;
            }
        }

        mp3dec_frame_info_t info   = {0};
        int                 frames = mp3dec_decode_frame(&scratch->dec, inbuf + pos, fill - pos, scratch->pcm, &info);
        if (info.frame_bytes <= 0) {
            // No frame header in what is left; drop it and read fresh bytes
            // rather than spinning on the same window.
            pos = fill;
            continue;
        }
        pos += info.frame_bytes;
        if (frames <= 0) {
            continue;  // metadata/padding frame
        }
        if (frames > MP3_MAX_FRAMES) {
            frames = MP3_MAX_FRAMES;
        }

        if (src_rate == 0) {
            src_rate = info.hz;
            rs.step  = (float)src_rate / (float)SANTASRUN_SAMPLE_RATE;
            if (src_rate != SANTASRUN_SAMPLE_RATE) {
                ESP_LOGW(TAG, "%s is %u Hz, resampling to %u Hz (convert it to %u Hz for best quality)", file,
                         (unsigned)src_rate, (unsigned)SANTASRUN_SAMPLE_RATE, (unsigned)SANTASRUN_SAMPLE_RATE);
            } else {
                ESP_LOGI(TAG, "%u Hz, %d channel(s), %d kbps", (unsigned)src_rate, info.channels, info.bitrate_kbps);
            }
        }

        // minimp3 is interleaved with info.channels == 1 or 2; the codec
        // wants stereo, so mono becomes a duplicate of the single channel.
        if (info.channels == 1) {
            for (int i = 0; i < frames; i++) {
                stereo[2 * i]     = (int16_t)scratch->pcm[i];
                stereo[2 * i + 1] = (int16_t)scratch->pcm[i];
            }
        } else {
            memcpy(stereo, scratch->pcm, (size_t)frames * 2 * sizeof(int16_t));
        }

        int out_frames = rs_feed(&rs, stereo, frames, outbuf, MP3_OUT_FRAMES);
        if (out_frames <= 0) {
            continue;
        }

        size_t    written = 0;
        esp_err_t err =
            i2s_channel_write(i2s, outbuf, (size_t)(out_frames * 2 * sizeof(int16_t)), &written, portMAX_DELAY);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s_channel_write failed: %s", esp_err_to_name(err));
            goto done;
        }
    }

done:
    if (f != NULL) {
        fclose(f);
    }
    free(inbuf);
    free(scratch);
    free(stereo);
    free(outbuf);
    s_player_open = false;
    vTaskDelete(NULL);
}

bool santasrun_mp3_start(i2s_chan_handle_t i2s, char const* file) {
    if (i2s == NULL || file == NULL) {
        return false;
    }
    if (s_player_open) {
        return true;  // already playing
    }
    s_i2s         = i2s;
    s_player_open = true;

    // The file name lives in the app's rodata, which stays mapped for the
    // app's lifetime, so the task can keep pointing at it.
    BaseType_t ok =
        xTaskCreatePinnedToCore(mp3_task, "mp3", MP3_TASK_STACK, (void*)file, MP3_TASK_PRIO, NULL, MP3_TASK_CORE);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "failed to create the player task");
        s_player_open = false;
        return false;
    }
    return true;
}
