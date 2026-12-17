/*
 * Copyright 2026 LiveKit, Inc.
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

#include "livekit/audio_device_watch.h"

#include <atomic>

namespace livekit_ffi {

namespace {
std::atomic<size_t> live_listenings{0};
std::atomic<size_t> live_listeners{0};
std::atomic<size_t> live_system_holds{0};
std::atomic<size_t> stopping_watches{0};
}  // namespace

AudioDeviceWatch::AudioDeviceWatch(
    rust::Box<AudioDeviceWatchCallbackWrapper> callback)
    : callback_(std::move(callback)) {
  platform_ = start_platform(this);
}

AudioDeviceWatch::~AudioDeviceWatch() {
  platform_.reset();
}

bool AudioDeviceWatch::is_watching() const {
  return platform_ && platform_->is_watching();
}

void AudioDeviceWatch::raise_for_test(
    rust::Slice<const AudioSystemNotice> notices) const {
  if (platform_) {
    platform_->raise_for_test(notices, true);
  }
}

void AudioDeviceWatch::raise_later_for_test(
    rust::Slice<const AudioSystemNotice> notices) const {
  if (platform_) {
    platform_->raise_for_test(notices, false);
  }
}

void AudioDeviceWatch::deliver(AudioDeviceChange change,
                               bool is_raised_for_test) const {
  callback_->on_change(change, is_raised_for_test);
}

std::unique_ptr<AudioDeviceWatch> create_audio_device_watch(
    rust::Box<AudioDeviceWatchCallbackWrapper> callback) {
  auto watch = std::make_unique<AudioDeviceWatch>(std::move(callback));
  if (!watch->is_watching()) {
    return nullptr;
  }
  return watch;
}

size_t live_audio_device_watch_count() {
  return live_listenings.load(std::memory_order_relaxed);
}

void count_audio_device_listening_made() {
  live_listenings.fetch_add(1, std::memory_order_relaxed);
}

void count_audio_device_listening_freed() {
  live_listenings.fetch_sub(1, std::memory_order_relaxed);
}

size_t live_audio_device_listener_count() {
  return live_listeners.load(std::memory_order_relaxed);
}

void count_audio_device_listener_added() {
  live_listeners.fetch_add(1, std::memory_order_relaxed);
}

void count_audio_device_listener_removed() {
  live_listeners.fetch_sub(1, std::memory_order_relaxed);
}

size_t live_audio_device_system_hold_count() {
  return live_system_holds.load(std::memory_order_seq_cst);
}

void count_audio_device_system_hold_made() {
  live_system_holds.fetch_add(1, std::memory_order_seq_cst);
}

void count_audio_device_system_hold_freed() {
  live_system_holds.fetch_sub(1, std::memory_order_seq_cst);
}

size_t stopping_audio_device_watch_count() {
  return stopping_watches.load(std::memory_order_seq_cst);
}

void count_audio_device_watch_stopping_began() {
  stopping_watches.fetch_add(1, std::memory_order_seq_cst);
}

void count_audio_device_watch_stopping_ended() {
  stopping_watches.fetch_sub(1, std::memory_order_seq_cst);
}

}  // namespace livekit_ffi
