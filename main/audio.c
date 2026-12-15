// =====================================================================
//  Santa's Run  --  audio.c
//  Same bring-up order SynthEngine3D's audio mixer uses: the BSP owns
//  the I2S channel, so we fetch its handle, disable the channel to
//  change its rate, re-enable it, then apply the global volume/amplifier
//  routing (which is separate for speaker and headphones).
// =====================================================================

#include "audio.h"
#include "app_volume.h"
#include "bsp/audio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"

static char const TAG[] = "audio";

// Not in the public BSP header, but exported by the BSP.
extern void bsp_audio_initialize(uint32_t rate);

bool santasrun_audio_init(i2s_chan_handle_t* out_handle) {
    if (out_handle == NULL) {
        return false;
    }

    bsp_audio_initialize(SANTASRUN_SAMPLE_RATE);

    i2s_chan_handle_t handle = NULL;
    esp_err_t         err    = bsp_audio_get_i2s_handle(&handle);
    if (err != ESP_OK || handle == NULL) {
        ESP_LOGE(TAG, "bsp_audio_get_i2s_handle failed: %d", err);
        return false;
    }

    // Rate changes are only accepted while the channel is idle. It may
    // already be disabled (fresh boot) -- ESP_ERR_INVALID_STATE is fine.
    err = i2s_channel_disable(handle);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "i2s_channel_disable failed: %s", esp_err_to_name(err));
    }

    err = bsp_audio_set_rate(SANTASRUN_SAMPLE_RATE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bsp_audio_set_rate(%u) failed: %d", (unsigned)SANTASRUN_SAMPLE_RATE, err);
        return false;
    }

    err = i2s_channel_enable(handle);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "i2s_channel_enable failed: %s", esp_err_to_name(err));
        return false;
    }

    app_volume_init();  // amplifier + persisted volume for the current jack state

    *out_handle = handle;
    ESP_LOGI(TAG, "I2S ready at %u Hz", (unsigned)SANTASRUN_SAMPLE_RATE);
    return true;
}
