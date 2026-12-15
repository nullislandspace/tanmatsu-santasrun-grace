// =====================================================================
//  Santa's Run  --  main.c
//  A port of cavac.at's 2012 Christmas demo (xmas2012) to the Tanmatsu.
//
//  Frame pipeline: the display driver's two framebuffers are wrapped in
//  pax_buf_t with the panel's rotation applied, so everything above is
//  written in logical 800x480 coordinates. Each frame is submitted to the
//  PPA as an ordered batch of fills and alpha blends into the back buffer
//  (ppa_queue), the batch is waited for by job id, then the buffer is
//  handed to the display by page flip and the next frame is drawn into the
//  other one -- classic double buffering, with the refresh interrupt
//  telling us when the display has let go of a buffer.
//
//  Esc or F1 leaves the demo. The volume keys adjust the global volume and
//  persist it to NVS (app_volume.c), separately for speaker and headphones
//  depending on the audio jack state.
// =====================================================================

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "app_volume.h"
#include "assets.h"
#include "audio.h"
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "driver/gpio.h"
#include "esp_cache.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_types.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "gl_input.h"
#include "graceloader.h"
#include "hal/lcd_types.h"
#include "mp3_player.h"
#include "nvs_flash.h"
#include "pax_gfx.h"
#include "portmacro.h"
#include "ppa_queue.h"
#include "santasrun.h"

#define FB_COUNT 2  // one buffer the PPA draws into, one the display scans out

static char const TAG[] = "main";

static size_t                 s_raw_w         = 0;  // panel memory dims (480 x 800)
static size_t                 s_raw_h         = 0;
static esp_lcd_panel_handle_t s_panel         = NULL;
static pax_buf_t              s_fbs[FB_COUNT] = {{0}, {0}};
static int                    s_fb_back       = 1;  // the display shows the other one
static QueueHandle_t          s_input_queue   = NULL;
static QueueHandle_t          s_refresh_sem   = NULL;

static santasrun_assets_t s_assets;
static santasrun_t        s_scene;

// Called by graceloader from the display's refresh interrupt.
static bool on_refresh_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t* edata, void* user_ctx) {
    (void)panel;
    (void)edata;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_refresh_sem, &woken);
    return woken == pdTRUE;
}

// Hand the back buffer to the display, then wait until the display has let
// go of the buffer we want to draw into next. With num_fbs = 2 draw_bitmap
// only selects a buffer for the next refresh (see graceloader.h), so this is
// a page flip and not a copy.
static void present(void) {
    pax_buf_t* fb = &s_fbs[s_fb_back];
    void*      px = pax_buf_get_pixels_rw(fb);

    // The PPA wrote this buffer by DMA behind the CPU cache: write back and
    // drop the lines so the frame in memory is the frame being displayed.
    esp_cache_msync(px, pax_buf_get_size(fb),
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, (int)s_raw_w, (int)s_raw_h, px);

    xSemaphoreTake(s_refresh_sem, 0);  // drop a give from before the selection
    if (xSemaphoreTake(s_refresh_sem, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "no refresh done; continuing without vsync sync");
    }
    s_fb_back = 1 - s_fb_back;
}

// Drain the input queue. Volume/jack events go to app_volume first; Esc or
// F1 ends the demo.
static bool handle_input(void) {
    bsp_input_event_t event;
    while (xQueueReceive(s_input_queue, &event, 0) == pdTRUE) {
        if (app_volume_handle_event(&event)) {
            continue;
        }
        if (event.type == INPUT_EVENT_TYPE_NAVIGATION) {
            if (event.args_navigation.key == BSP_INPUT_NAVIGATION_KEY_F1 && event.args_navigation.state) {
                ESP_LOGI(TAG, "F1: exiting");
                return true;
            }
        } else if (event.type == INPUT_EVENT_TYPE_SCANCODE) {
            uint32_t scancode = event.args_scancode.scancode & ~BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
            if (scancode == BSP_INPUT_SCANCODE_ESC) {
                ESP_LOGI(TAG, "Esc: exiting");
                return true;
            }
        }
    }

    // Also poll Esc, so a key held across a frame boundary or one that only
    // arrives through the USB-keyboard path still ends the demo.
    bool pressed = false;
    if (gl_input_read_scancode(BSP_INPUT_SCANCODE_ESC, &pressed) == ESP_OK && pressed) {
        ESP_LOGI(TAG, "Esc held: exiting");
        return true;
    }
    return false;
}

// Report the panel's own pixel format / endianness / rotation so the artwork
// cache can be built in exactly the same layout: then every PPA job is a
// straight copy with no conversion or rotation on either side.
static bool setup_display(pax_orientation_t* out_orientation, pax_buf_type_t* out_format, bool* out_reversed) {
    bsp_display_color_format_t color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB;
    bsp_display_endianness_t   endian       = BSP_DISPLAY_ENDIAN_LITTLE;

    esp_err_t res = bsp_display_get_parameters(&s_raw_w, &s_raw_h, &color_format, &endian);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "bsp_display_get_parameters failed: %d", res);
        return false;
    }

    pax_buf_type_t format = PAX_BUF_16_565RGB;
    switch (color_format) {
        case BSP_DISPLAY_COLOR_FORMAT_16_565RGB:
            format = PAX_BUF_16_565RGB;
            break;
        case BSP_DISPLAY_COLOR_FORMAT_24_888RGB:
            format = PAX_BUF_24_888RGB;
            break;
        case BSP_DISPLAY_COLOR_FORMAT_32_8888ARGB:
            format = PAX_BUF_32_8888ARGB;
            break;
        default:
            ESP_LOGE(TAG, "Unsupported display color format %d", (int)color_format);
            return false;
    }

    pax_orientation_t orientation = PAX_O_UPRIGHT;
    switch (bsp_display_get_default_rotation()) {
        case BSP_DISPLAY_ROTATION_90:
            orientation = PAX_O_ROT_CCW;
            break;
        case BSP_DISPLAY_ROTATION_180:
            orientation = PAX_O_ROT_HALF;
            break;
        case BSP_DISPLAY_ROTATION_270:
            orientation = PAX_O_ROT_CW;
            break;
        default:
            break;
    }
    if (orientation != PAX_O_ROT_CW && orientation != PAX_O_UPRIGHT) {
        ESP_LOGE(TAG, "ppa_queue does not implement orientation %d", (int)orientation);
        return false;
    }

    bool const reversed = (endian == BSP_DISPLAY_ENDIAN_BIG);

    // The artwork cache is RGB565 with a colour key, and ppa_queue_blend_key()
    // composites 16-bit onto 16-bit: a 24/32-bit panel would need a different
    // artwork format, so stop here rather than blit garbage.
    if (format != PAX_BUF_16_565RGB) {
        ESP_LOGE(TAG, "Panel is not RGB565 (format %d); the renderer needs RGB565", (int)format);
        return false;
    }

    // The driver's own framebuffers.
    void* fb_px[FB_COUNT] = {NULL, NULL};
    res                   = bsp_display_get_panel(&s_panel);
    if (res == ESP_OK) {
        res = esp_lcd_dpi_panel_get_frame_buffer(s_panel, FB_COUNT, &fb_px[0], &fb_px[1]);
    }
    if (res != ESP_OK || fb_px[0] == NULL || fb_px[1] == NULL) {
        ESP_LOGE(TAG, "Failed to get the display's framebuffers: %s", esp_err_to_name(res));
        return false;
    }

    for (int i = 0; i < FB_COUNT; i++) {
        pax_buf_init(&s_fbs[i], fb_px[i], (int)s_raw_w, (int)s_raw_h, format);
        pax_buf_reversed(&s_fbs[i], reversed);
        pax_buf_set_orientation(&s_fbs[i], orientation);

        // Start both buffers off empty and get that out of the cache: the PPA
        // writes them by DMA behind the cache, so a leftover dirty line from
        // this memset would later be written back over PPA output.
        memset(pax_buf_get_pixels_rw(&s_fbs[i]), 0, pax_buf_get_size(&s_fbs[i]));
        esp_cache_msync(
            pax_buf_get_pixels_rw(&s_fbs[i]), pax_buf_get_size(&s_fbs[i]),
            ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
    }

    s_refresh_sem = xSemaphoreCreateBinary();
    if (s_refresh_sem == NULL) {
        ESP_LOGE(TAG, "Failed to create the refresh semaphore");
        return false;
    }
    esp_lcd_dpi_panel_event_callbacks_t const cbs = {.on_refresh_done = on_refresh_done};
    res                                           = graceloader_display_register_callbacks(&cbs, NULL);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register the refresh callback: %s", esp_err_to_name(res));
        return false;
    }

    ESP_LOGI(TAG, "Display: %zux%" PRIuPTR " raw, %dx%d logical, format %d, orientation %d", s_raw_w, s_raw_h,
             pax_buf_get_width(&s_fbs[0]), pax_buf_get_height(&s_fbs[0]), (int)format, (int)orientation);
    *out_orientation = orientation;
    *out_format      = format;
    *out_reversed    = reversed;
    return true;
}

void app_main(void) {
    gpio_install_isr_service(0);

    esp_err_t res = nvs_flash_init();
    if (res == ESP_ERR_NVS_NO_FREE_PAGES || res == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        res = nvs_flash_erase();
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Failed to erase NVS flash: %d", res);
            return;
        }
        res = nvs_flash_init();
    }
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize NVS flash: %d", res);
        return;
    }

    // Two framebuffers, so present() flips instead of copying.
    bsp_configuration_t const bsp_configuration = {
        .display =
            {
                .requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB,
                .num_fbs                = FB_COUNT,
            },
    };
    res = bsp_device_initialize(&bsp_configuration);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "bsp_device_initialize failed: %d", res);
        return;
    }

    ESP_ERROR_CHECK(gl_input_get_queue(&s_input_queue));

    pax_orientation_t orientation = PAX_O_UPRIGHT;
    pax_buf_type_t    format      = PAX_BUF_16_565RGB;
    bool              reversed    = false;
    if (!setup_display(&orientation, &format, &reversed)) {
        return;
    }

    if (!ppa_queue_init()) {
        ESP_LOGE(TAG, "PPA queue init failed");
        return;
    }
    if (!santasrun_assets_load(&s_assets, format, reversed, orientation)) {
        ESP_LOGE(TAG, "Could not load the demo's artwork from %s/assets", graceloader_get_install_basepath());
        return;
    }

    santasrun_init(&s_scene);

    i2s_chan_handle_t i2s = NULL;
    if (santasrun_audio_init(&i2s)) {
        santasrun_mp3_start(i2s, "snowman.mp3");
    } else {
        ESP_LOGW(TAG, "Audio unavailable; running the demo silently");
    }

    int64_t  t_start  = esp_timer_get_time();
    int64_t  t_report = t_start;
    uint64_t frames   = 0;

    for (;;) {
        if (handle_input()) {
            break;
        }

        santasrun_step(&s_scene);
        int last_job = santasrun_draw(&s_scene, &s_fbs[s_fb_back], &s_assets);
        if (last_job >= 0) {
            ppa_queue_wait_job((uint32_t)last_job);
        } else {
            ppa_queue_wait_all();
        }
        present();

        frames++;
        int64_t const now = esp_timer_get_time();
        if (now - t_report >= 5 * 1000 * 1000) {
            ESP_LOGI(TAG, "%u fps after %" PRIu64 " frames, %u KB internal / %u KB SPIRAM free",
                     (unsigned)((frames * 1000000) / (uint64_t)(now - t_report)), frames,
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
            t_report = now;
        }
    }

    ESP_LOGI(TAG, "Ran %" PRIu64 " frames in %d ms", frames, (int)((esp_timer_get_time() - t_start) / 1000));
    santasrun_assets_free(&s_assets);
    graceloader_display_register_callbacks(NULL, NULL);
    bsp_device_restart_to_launcher();
}
