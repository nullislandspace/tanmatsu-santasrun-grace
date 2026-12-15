#pragma once
// =====================================================================
//  Santa's Run  --  mp3_player.h
//  One looping MP3 stream straight to I2S. The music was converted to
//  44100 Hz mono MP3 on the PC, so playback is decode -> stereo ->
//  blocking I2S write, with a linear resampler only as a safety net if a
//  file ever comes in at another rate.
// =====================================================================

#include <stdbool.h>
#include "driver/i2s_types.h"

// Start the looping player task for `<install base>/assets/<file>`.
// Returns false if the buffers or the task could not be created; a failed
// player never affects the video.
bool santasrun_mp3_start(i2s_chan_handle_t i2s, char const* file);
