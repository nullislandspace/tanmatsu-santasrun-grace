#pragma once
// =====================================================================
//  Santa's Run  --  audio.h
//  Bring up the BSP audio path at the sample rate the demo's music was
//  converted to on the PC (44100 Hz), hand out the I2S channel the MP3
//  player writes into, and apply the launcher's persisted speaker or
//  headphone volume (app_volume.c).
// =====================================================================

#include <stdbool.h>
#include "driver/i2s_types.h"

#define SANTASRUN_SAMPLE_RATE 44100

bool santasrun_audio_init(i2s_chan_handle_t* out_handle);
