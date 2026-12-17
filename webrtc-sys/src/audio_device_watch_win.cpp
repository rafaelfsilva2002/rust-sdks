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

// clang-format off
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
// clang-format on

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "rtc_base/checks.h"

namespace livekit_ffi {

namespace {

// PKEY_AudioEngine_DeviceFormat, spelled out: the header only declares it
// unless <initguid.h> comes first, which would also define every other key and
// GUID it names in this file.
constexpr PROPERTYKEY kDeviceFormatKey = {
    {0xf19f064d,
     0x082c,
     0x4e27,
     {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}},
    0};

// PKEY_Device_FriendlyName, for a test to raise a property the watch ignores.
constexpr PROPERTYKEY kFriendlyNameKey = {
    {0xa45c254e,
     0xdf1c,
     0x4efd,
     {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14};

constexpr wchar_t kTestDeviceId[] = L"{livekit.audio_device_watch.test}";

// Set on a thread while a test raises a notification on it; the MMDevice
// API's own threads never set it.
thread_local bool is_raising_for_test = false;

// Registered with the MMDevice API, which keeps its own references until it is
// unregistered.
class NotificationClient final : public IMMNotificationClient {
 public:
  explicit NotificationClient(const AudioDeviceWatch* owner) : owner_(owner) {
    count_audio_device_listening_made();
  }

  NotificationClient(const NotificationClient&) = delete;
  NotificationClient& operator=(const NotificationClient&) = delete;

  void tell(AudioDeviceChange change) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Read under the lock: detach clears it first, then waits for the lock.
    const AudioDeviceWatch* owner = owner_.load();
    if (!owner) {
      return;
    }
    delivering_thread_.store(std::this_thread::get_id());
    owner->deliver(change, is_raising_for_test);
    delivering_thread_.store(std::thread::id());
  }

  // No delivery starts once it begins; it waits for one in flight.
  void detach() {
    // Locking mutex_ from inside a delivery would never return.
    RTC_CHECK(delivering_thread_.load() != std::this_thread::get_id())
        << "an AudioDeviceWatch destroyed from its own callback";
    owner_.store(nullptr);
    count_audio_device_watch_stopping_began();
    std::lock_guard<std::mutex> lock(mutex_);
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

  ULONG STDMETHODCALLTYPE Release() override {
    ULONG left = --references_;
    if (left == 0) {
      delete this;
    }
    return left;
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
    if (!object) {
      return E_POINTER;
    }
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
      *object = static_cast<IMMNotificationClient*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
    tell(AudioDeviceChange::Devices);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
    tell(AudioDeviceChange::Devices);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
    tell(AudioDeviceChange::Devices);
    return S_OK;
  }

  // Called once per role. A call follows the console and communications
  // defaults; the multimedia one is left out.
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow,
                                                   ERole role,
                                                   LPCWSTR) override {
    if (role != eConsole && role != eCommunications) {
      return S_OK;
    }
    if (flow == eRender) {
      tell(AudioDeviceChange::DefaultOutput);
    } else if (flow == eCapture) {
      tell(AudioDeviceChange::DefaultInput);
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override {
    if (key.fmtid == kDeviceFormatKey.fmtid &&
        key.pid == kDeviceFormatKey.pid) {
      tell(AudioDeviceChange::Format);
    }
    return S_OK;
  }

 private:
  ~NotificationClient() { count_audio_device_listening_freed(); }

  std::atomic<ULONG> references_{1};
  // Held while delivering.
  std::mutex mutex_;
  std::atomic<const AudioDeviceWatch*> owner_;
  std::atomic<std::thread::id> delivering_thread_{};
};

enum class Registration { Pending, Registered, Refused };

// Calls the client the way the MMDevice API would for `notice`.
void raise_on(NotificationClient* client, AudioSystemNotice notice) {
  switch (notice) {
    case AudioSystemNotice::DeviceListChanged:
      client->OnDeviceStateChanged(kTestDeviceId, DEVICE_STATE_ACTIVE);
      break;
    case AudioSystemNotice::FirstDeviceUnlisted:
      client->OnDeviceRemoved(kTestDeviceId);
      break;
    case AudioSystemNotice::FirstDeviceListedAgain:
      client->OnDeviceAdded(kTestDeviceId);
      break;
    case AudioSystemNotice::DefaultInputChanged:
      client->OnDefaultDeviceChanged(eCapture, eCommunications, kTestDeviceId);
      break;
    case AudioSystemNotice::DefaultOutputChanged:
      client->OnDefaultDeviceChanged(eRender, eConsole, kTestDeviceId);
      break;
    case AudioSystemNotice::DefaultOutputForMediaChanged:
      client->OnDefaultDeviceChanged(eRender, eMultimedia, kTestDeviceId);
      break;
    case AudioSystemNotice::SampleRateChanged:
      client->OnPropertyValueChanged(kTestDeviceId, kDeviceFormatKey);
      break;
    case AudioSystemNotice::UnrelatedPropertyChanged:
      client->OnPropertyValueChanged(kTestDeviceId, kFriendlyNameKey);
      break;
    default:
      break;
  }
}

// Registers from a thread of its own in the multithreaded apartment, so the
// caller's apartment does not matter and CoUninitialize runs on the thread
// that initialized COM even when the watch is dropped elsewhere.
class WinPlatform final : public AudioDeviceWatch::Platform {
 public:
  explicit WinPlatform(const AudioDeviceWatch* owner)
      : client_(new NotificationClient(owner)) {
    thread_ = std::thread([this] { run(); });
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock,
                  [this] { return registration_ != Registration::Pending; });
  }

  ~WinPlatform() override {
    client_->detach();
    std::vector<std::thread> raisers;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      is_stopping_ = true;
      raisers.swap(raisers_);
    }
    changed_.notify_all();
    // They hold client_ raw; detached, it tells them nothing.
    for (std::thread& raiser : raisers) {
      raiser.join();
    }
    thread_.join();
    client_->Release();
    count_audio_device_watch_stopping_ended();
  }

  bool is_watching() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return registration_ == Registration::Registered;
  }

  void raise_for_test(rust::Slice<const AudioSystemNotice> notices,
                      bool is_waited) const override {
    std::vector<AudioSystemNotice> raised(notices.begin(), notices.end());
    NotificationClient* client = client_;
    auto raise = [client, raised] {
      is_raising_for_test = true;
      for (AudioSystemNotice notice : raised) {
        raise_on(client, notice);
      }
      is_raising_for_test = false;
    };
    if (is_waited) {
      raise();
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    raisers_.emplace_back(raise);
  }

 private:
  void run() {
    HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* enumerator = nullptr;
    bool is_registered = false;
    if (SUCCEEDED(initialized) &&
        SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                   CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void**>(&enumerator)))) {
      is_registered =
          SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(client_));
    }
    if (is_registered) {
      count_audio_device_listener_added();
    }

    {
      std::unique_lock<std::mutex> lock(mutex_);
      registration_ =
          is_registered ? Registration::Registered : Registration::Refused;
      changed_.notify_all();
      changed_.wait(lock, [this] { return is_stopping_; });
    }

    if (is_registered) {
      if (SUCCEEDED(
              enumerator->UnregisterEndpointNotificationCallback(client_))) {
        count_audio_device_listener_removed();
      }
    }
    if (enumerator) {
      enumerator->Release();
    }
    if (SUCCEEDED(initialized)) {
      CoUninitialize();
    }
  }

  NotificationClient* client_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  Registration registration_ = Registration::Pending;
  bool is_stopping_ = false;
  // Threads of raise_later_for_test, joined by the destructor.
  mutable std::vector<std::thread> raisers_;
  std::thread thread_;
};

}  // namespace

std::unique_ptr<AudioDeviceWatch::Platform> AudioDeviceWatch::start_platform(
    const AudioDeviceWatch* owner) {
  return std::make_unique<WinPlatform>(owner);
}

}  // namespace livekit_ffi
