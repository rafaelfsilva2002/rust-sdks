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

#include <Block.h>
#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "rtc_base/checks.h"

namespace livekit_ffi {

namespace {

// kAudioObjectPropertyElementMain is macOS 12+; the deployment target is 10.15.
constexpr AudioObjectPropertyElement kElementMain = 0;

constexpr AudioObjectPropertyAddress kDevicesAddress = {
    kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kElementMain};

constexpr AudioObjectPropertyAddress kSystemAddresses[] = {
    kDevicesAddress,
    {kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, kElementMain},
    {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kElementMain},
};

// What a Bluetooth headset switching between A2DP and HFP, or a headphone
// jack, looks like on a device.
constexpr AudioObjectPropertyAddress kDeviceAddresses[] = {
    {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput, kElementMain},
    {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kElementMain},
    {kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kElementMain},
    {kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeInput, kElementMain},
    {kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, kElementMain},
};

char queue_key;
// Only so the queue's context is not null, which dispatch requires before it
// calls a finalizer.
char queue_context;

// Captured by the listener block, so its copies live and die with the block's:
// the count falls back once the HAL and the watch both let go of the block.
struct BlockToken {
  BlockToken() { count_audio_device_system_hold_made(); }
  BlockToken(const BlockToken&) { count_audio_device_system_hold_made(); }
  BlockToken& operator=(const BlockToken&) = delete;
  ~BlockToken() { count_audio_device_system_hold_freed(); }
};

std::vector<AudioObjectID> list_devices() {
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(
          kAudioObjectSystemObject, &kDevicesAddress, 0, nullptr, &size) != noErr) {
    return {};
  }
  std::vector<AudioObjectID> devices(size / sizeof(AudioObjectID));
  if (AudioObjectGetPropertyData(
          kAudioObjectSystemObject, &kDevicesAddress, 0, nullptr, &size, devices.data()) != noErr) {
    return {};
  }
  devices.resize(size / sizeof(AudioObjectID));
  return devices;
}

AudioObjectPropertyAddress address_of(AudioObjectPropertySelector selector) {
  return {selector, kAudioObjectPropertyScopeGlobal, kElementMain};
}

// Shared by the platform and, weakly, by the listener block, so a block the
// HAL queues after teardown finds nothing to deliver to.
struct Listening {
  explicit Listening(const AudioDeviceWatch* owner) : owner(owner) {
    count_audio_device_listening_made();
  }

  ~Listening() {
    count_audio_device_listening_freed();
    if (listener) {
      Block_release(listener);
    }
    if (queue) {
      dispatch_release(queue);
    }
  }

  // Queue only.
  void hear(UInt32 count, const AudioObjectPropertyAddress* addresses) {
    if (!owner.load()) {
      return;
    }
    // One notification may carry several addresses; each change is told once.
    bool has_devices = false;
    bool has_default_input = false;
    bool has_default_output = false;
    bool has_format = false;
    for (UInt32 i = 0; i < count; ++i) {
      switch (addresses[i].mSelector) {
        case kAudioHardwarePropertyDevices:
          has_devices = true;
          break;
        case kAudioHardwarePropertyDefaultInputDevice:
          has_default_input = true;
          break;
        case kAudioHardwarePropertyDefaultOutputDevice:
          has_default_output = true;
          break;
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyDataSource:
          has_format = true;
          break;
        default:
          break;
      }
    }
    if (has_devices) {
      follow_devices();
      tell(AudioDeviceChange::Devices);
    }
    if (has_default_input) {
      tell(AudioDeviceChange::DefaultInput);
    }
    if (has_default_output) {
      tell(AudioDeviceChange::DefaultOutput);
    }
    if (has_format) {
      tell(AudioDeviceChange::Format);
    }
  }

  // Queue only. Read again for each change: once teardown has begun, no
  // delivery starts.
  void tell(AudioDeviceChange change) {
    if (const AudioDeviceWatch* watching = owner.load()) {
      watching->deliver(change, is_raising_for_test);
    }
  }

  // Queue only: listens to the format of every device listed now and stops
  // listening to the ones gone.
  void follow_devices() {
    std::vector<AudioObjectID> listed = list_devices();
    std::set<AudioObjectID> now(listed.begin(), listed.end());
    now.erase(unlisted_for_test);
    for (auto it = followed.begin(); it != followed.end();) {
      if (now.count(it->first)) {
        ++it;
        continue;
      }
      stop_listening_to(it->first, it->second);
      it = followed.erase(it);
    }
    for (AudioObjectID device : now) {
      if (!followed.count(device)) {
        followed[device] = listen_to(device);
      }
    }
  }

  // The addresses the HAL accepted a listener for.
  std::vector<AudioObjectPropertyAddress> listen_to(AudioObjectID device) {
    std::vector<AudioObjectPropertyAddress> added;
    for (const AudioObjectPropertyAddress& address : kDeviceAddresses) {
      if (AudioObjectHasProperty(device, &address) && add(device, address)) {
        added.push_back(address);
      }
    }
    return added;
  }

  void stop_listening_to(AudioObjectID device,
                         const std::vector<AudioObjectPropertyAddress>& addresses) {
    for (const AudioObjectPropertyAddress& address : addresses) {
      remove(device, address);
    }
  }

  bool add(AudioObjectID object, const AudioObjectPropertyAddress& address) {
    if (AudioObjectAddPropertyListenerBlock(object, &address, queue, listener) != noErr) {
      return false;
    }
    count_audio_device_listener_added();
    return true;
  }

  // A device already gone answers kAudioHardwareBadObjectError: its listeners
  // went with it, so there is nothing left to remove.
  OSStatus remove(AudioObjectID object, const AudioObjectPropertyAddress& address) {
    OSStatus status = AudioObjectRemovePropertyListenerBlock(object, &address, queue, listener);
    if (status == noErr || status == kAudioHardwareBadObjectError) {
      count_audio_device_listener_removed();
    }
    return status;
  }

  // Null once the watch is being destroyed. Cleared off the queue; the
  // destructor then waits on the queue before the watch is freed.
  std::atomic<const AudioDeviceWatch*> owner;
  dispatch_queue_t queue = nullptr;
  // Block_copy'd once: removing a listener needs the very block that was
  // added, and a block literal without ARC lives on the stack.
  AudioObjectPropertyListenerBlock listener = nullptr;
  // Filled by the constructor, then read by the destructor only.
  std::vector<AudioObjectPropertyAddress> system_listened;
  // Queue only, until the destructor has cleared `owner`.
  std::map<AudioObjectID, std::vector<AudioObjectPropertyAddress>> followed;
  bool is_watching = false;
  // Queue only. kAudioObjectUnknown names no device.
  AudioObjectID unlisted_for_test = kAudioObjectUnknown;
  bool is_raising_for_test = false;
};

enum class Unlisting { Unchanged, First, None };

class MacPlatform final : public AudioDeviceWatch::Platform {
 public:
  explicit MacPlatform(const AudioDeviceWatch* owner)
      : listening_(std::make_shared<Listening>(owner)) {
    Listening* listening = listening_.get();
    listening->queue = dispatch_queue_create("livekit.audio_device_watch", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_set_specific(listening->queue, &queue_key, listening, nullptr);
    count_audio_device_system_hold_made();
    dispatch_set_context(listening->queue, &queue_context);
    // Runs once the HAL and the watch both released the queue.
    dispatch_set_finalizer_f(listening->queue,
                             [](void*) { count_audio_device_system_hold_freed(); });
    std::weak_ptr<Listening> weak = listening_;
    BlockToken token;
    listening->listener = Block_copy(^(UInt32 count, const AudioObjectPropertyAddress* addresses) {
      (void)token;
      if (std::shared_ptr<Listening> held = weak.lock()) {
        held->hear(count, addresses);
      }
    });

    for (const AudioObjectPropertyAddress& address : kSystemAddresses) {
      if (listening->add(kAudioObjectSystemObject, address)) {
        listening->system_listened.push_back(address);
      } else if (address.mSelector == kAudioHardwarePropertyDevices) {
        return;
      }
    }
    listening->is_watching = true;
    dispatch_sync(listening->queue, ^{
      listening->follow_devices();
    });
  }

  ~MacPlatform() override {
    Listening* listening = listening_.get();
    // dispatch_sync onto the queue running this would never return.
    RTC_CHECK(dispatch_get_specific(&queue_key) != listening)
        << "an AudioDeviceWatch destroyed from its own callback";

    listening->owner.store(nullptr);
    count_audio_device_watch_stopping_began();
    // Waits for a delivery in flight. From here on no block delivers, and none
    // touches `followed` again.
    dispatch_sync_f(listening->queue, nullptr, [](void*) {});
    for (const AudioObjectPropertyAddress& address : listening->system_listened) {
      OSStatus status = listening->remove(kAudioObjectSystemObject, address);
      RTC_DCHECK(status == noErr) << "the HAL kept a listener: " << status;
    }
    for (const auto& [device, addresses] : listening->followed) {
      listening->stop_listening_to(device, addresses);
    }
    listening->system_listened.clear();
    listening->followed.clear();
    // Drains a block the HAL queued while the listeners were being removed.
    dispatch_sync_f(listening->queue, nullptr, [](void*) {});
    count_audio_device_watch_stopping_ended();
  }

  bool is_watching() const override { return listening_->is_watching; }

  void raise_for_test(rust::Slice<const AudioSystemNotice> notices,
                      bool is_waited) const override {
    std::vector<AudioObjectPropertyAddress> addresses;
    Unlisting unlisting = Unlisting::Unchanged;
    for (AudioSystemNotice notice : notices) {
      switch (notice) {
        case AudioSystemNotice::DeviceListChanged:
          addresses.push_back(kDevicesAddress);
          break;
        case AudioSystemNotice::FirstDeviceUnlisted:
          unlisting = Unlisting::First;
          addresses.push_back(kDevicesAddress);
          break;
        case AudioSystemNotice::FirstDeviceListedAgain:
          unlisting = Unlisting::None;
          addresses.push_back(kDevicesAddress);
          break;
        case AudioSystemNotice::DefaultInputChanged:
          addresses.push_back(address_of(kAudioHardwarePropertyDefaultInputDevice));
          break;
        case AudioSystemNotice::DefaultOutputChanged:
          addresses.push_back(address_of(kAudioHardwarePropertyDefaultOutputDevice));
          break;
        case AudioSystemNotice::DefaultOutputForMediaChanged:
          addresses.push_back(address_of(kAudioHardwarePropertyDefaultSystemOutputDevice));
          break;
        case AudioSystemNotice::SampleRateChanged:
          addresses.push_back(address_of(kAudioDevicePropertyNominalSampleRate));
          break;
        case AudioSystemNotice::UnrelatedPropertyChanged:
          addresses.push_back(address_of(kAudioDevicePropertyDeviceIsRunningSomewhere));
          break;
      }
    }

    // Weak, so a raise still queued when the watch goes finds nothing.
    std::weak_ptr<Listening> weak = listening_;
    dispatch_block_t raise = ^{
      std::shared_ptr<Listening> held = weak.lock();
      if (!held) {
        return;
      }
      if (unlisting == Unlisting::First) {
        auto listened = std::find_if(held->followed.begin(), held->followed.end(),
                                     [](const auto& device) { return !device.second.empty(); });
        held->unlisted_for_test =
            listened == held->followed.end() ? kAudioObjectUnknown : listened->first;
      } else if (unlisting == Unlisting::None) {
        held->unlisted_for_test = kAudioObjectUnknown;
      }
      held->is_raising_for_test = true;
      held->listener(static_cast<UInt32>(addresses.size()), addresses.data());
      held->is_raising_for_test = false;
    };
    if (is_waited) {
      dispatch_sync(listening_->queue, raise);
    } else {
      dispatch_async(listening_->queue, raise);
    }
  }

 private:
  std::shared_ptr<Listening> listening_;
};

}  // namespace

std::unique_ptr<AudioDeviceWatch::Platform> AudioDeviceWatch::start_platform(
    const AudioDeviceWatch* owner) {
  return std::make_unique<MacPlatform>(owner);
}

}  // namespace livekit_ffi
