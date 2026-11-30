/*
 * Copyright 2025 LiveKit, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <memory>

#include "api/scoped_refptr.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"
#include "modules/audio_processing/aec3/echo_canceller3.h"
#include "modules/audio_processing/audio_buffer.h"

namespace livekit_ffi {

struct AudioProcessingConfig {
  bool echo_canceller_enabled;
  bool gain_controller_enabled;
  bool high_pass_filter_enabled;
  bool noise_suppression_enabled;
  // The rest keeps WebRTC's own defaults unless create_apm_tuned sets it.
  int noise_suppression_level = 1;
  int maximum_internal_processing_rate = 32000;
  float gain_headroom_db = 5.0f;
  float gain_max_db = 50.0f;
  float gain_initial_db = 15.0f;
  float gain_max_change_db_per_second = 6.0f;
  float gain_max_output_noise_level_dbfs = -50.0f;

  webrtc::AudioProcessing::Config ToWebrtcConfig() const {
    webrtc::AudioProcessing::Config config;
    config.echo_canceller.enabled = echo_canceller_enabled;
    config.gain_controller2.enabled = gain_controller_enabled;
    config.gain_controller2.adaptive_digital.enabled = gain_controller_enabled;
    config.high_pass_filter.enabled = high_pass_filter_enabled;
    config.noise_suppression.enabled = noise_suppression_enabled;
    int level = noise_suppression_level < 0
                    ? 0
                    : (noise_suppression_level > 3 ? 3 : noise_suppression_level);
    config.noise_suppression.level =
        static_cast<webrtc::AudioProcessing::Config::NoiseSuppression::Level>(
            level);
    config.pipeline.maximum_internal_processing_rate =
        maximum_internal_processing_rate;
    auto& adaptive = config.gain_controller2.adaptive_digital;
    adaptive.headroom_db = gain_headroom_db;
    adaptive.max_gain_db = gain_max_db;
    adaptive.initial_gain_db = gain_initial_db;
    adaptive.max_gain_change_db_per_second = gain_max_change_db_per_second;
    adaptive.max_output_noise_level_dbfs = gain_max_output_noise_level_dbfs;
    return config;
  }
};

class AudioProcessingModule {
 public:
  AudioProcessingModule(const AudioProcessingConfig& config);

  int process_stream(const int16_t* src,
                     size_t src_len,
                     int16_t* dst,
                     size_t dst_len,
                     int sample_rate,
                     int num_channels);

  int process_reverse_stream(const int16_t* src,
                             size_t src_len,
                             int16_t* dst,
                             size_t dst_len,
                             int sample_rate,
                             int num_channels);

  int set_stream_delay_ms(int delay_ms);

 private:
  webrtc::scoped_refptr<webrtc::AudioProcessing> apm_;
};

std::unique_ptr<AudioProcessingModule> create_apm(
    bool echo_canceller_enabled,
    bool gain_controller_enabled,
    bool high_pass_filter_enabled,
    bool noise_suppression_enabled);

// As create_apm, with what it leaves at WebRTC's defaults given by the caller:
// the noise suppression level (0 low to 3 very high), the rate the module works
// at inside (32000 or 48000) and the adaptive digital gain's parameters.
std::unique_ptr<AudioProcessingModule> create_apm_tuned(
    bool echo_canceller_enabled,
    bool gain_controller_enabled,
    bool high_pass_filter_enabled,
    bool noise_suppression_enabled,
    int noise_suppression_level,
    int maximum_internal_processing_rate,
    float gain_headroom_db,
    float gain_max_db,
    float gain_initial_db,
    float gain_max_change_db_per_second,
    float gain_max_output_noise_level_dbfs);

}  // namespace livekit_ffi
