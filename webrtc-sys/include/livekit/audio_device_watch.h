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

#pragma once
#include <cstddef>
#include <memory>

#include "rust/cxx.h"

namespace livekit_ffi {
class AudioDeviceWatch;
}  // namespace livekit_ffi

#include "webrtc-sys/src/audio_device_watch.rs.h"

namespace livekit_ffi {

// Hears from the system when a sound device is added or removed, when the
// default input or output changes, or when a device changes format (a
// Bluetooth headset switching profile, a headphone jack). It asks nothing of
// libwebrtc's audio device module, so it works with no call going on.
//
// The callback runs on a thread of the watch's own (macOS: its serial
// dispatch queue; Windows: an MMDevice notification thread, one at a time).
// Once the destructor begins, no delivery starts; it waits for one in flight,
// so the callback must not destroy the watch nor wait on anything the
// destroying thread may hold.
class AudioDeviceWatch {
 public:
  // What each system does to listen. Destroying it stops every delivery and
  // waits for one in flight.
  class Platform {
   public:
    virtual ~Platform() = default;
    virtual bool is_watching() const = 0;
    // Raises `notices` through the entry point the system calls. Returns once
    // they are told when `is_waited`, at once otherwise.
    virtual void raise_for_test(rust::Slice<const AudioSystemNotice> notices,
                                bool is_waited) const = 0;
  };

  explicit AudioDeviceWatch(
      rust::Box<AudioDeviceWatchCallbackWrapper> callback);
  ~AudioDeviceWatch();
  AudioDeviceWatch(const AudioDeviceWatch&) = delete;
  AudioDeviceWatch& operator=(const AudioDeviceWatch&) = delete;

  bool is_watching() const;
  void raise_for_test(rust::Slice<const AudioSystemNotice> notices) const;
  void raise_later_for_test(rust::Slice<const AudioSystemNotice> notices) const;
  // Hands `change` to the Rust callback. Called by the platform only.
  void deliver(AudioDeviceChange change, bool is_raised_for_test) const;

 private:
  // Defined once per system: audio_device_watch_{mac.mm,win.cpp,none.cpp}.
  static std::unique_ptr<Platform> start_platform(
      const AudioDeviceWatch* owner);

  rust::Box<AudioDeviceWatchCallbackWrapper> callback_;
  // Declared after callback_ so it is destroyed first; the destructor also
  // resets it explicitly.
  std::unique_ptr<Platform> platform_;
};

// Null when the system offers no notification here or refused the listener.
std::unique_ptr<AudioDeviceWatch> create_audio_device_watch(
    rust::Box<AudioDeviceWatchCallbackWrapper> callback);

// For lifecycle tests, process-wide:
// - the platforms' listening states alive (macOS: the state the listener block
//   reaches weakly; Windows: the notification client, which the MMDevice API
//   holds until it is unregistered);
// - the listeners the system accepted and has not given back, by the answers
//   of its add and remove calls;
// - what the system may still hold of a watch, released or not by its answers
//   (macOS: the listener block and the dispatch queue; Windows: nothing more);
// - the watches whose destruction has begun, after the point from which they
//   start no delivery, and has not ended.
size_t live_audio_device_watch_count();
size_t live_audio_device_listener_count();
size_t live_audio_device_system_hold_count();
size_t stopping_audio_device_watch_count();

// Called by a platform as the counts above change.
void count_audio_device_listening_made();
void count_audio_device_listening_freed();
void count_audio_device_system_hold_made();
void count_audio_device_system_hold_freed();
void count_audio_device_listener_added();
void count_audio_device_listener_removed();
void count_audio_device_watch_stopping_began();
void count_audio_device_watch_stopping_ended();

}  // namespace livekit_ffi
