// Copyright 2026 LiveKit, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#[cxx::bridge(namespace = "livekit_ffi")]
pub mod ffi {
    /// What the system said changed among its sound devices.
    #[derive(Debug, PartialEq)]
    enum AudioDeviceChange {
        Devices,
        DefaultInput,
        DefaultOutput,
        Format,
    }

    /// A notification the system raises, for tests to raise it through the entry point the
    /// system calls. On macOS the notices raised together arrive as one notification carrying
    /// several properties; on Windows each is a call of its own.
    #[derive(Debug, Clone, Copy, PartialEq)]
    enum AudioSystemNotice {
        /// macOS: the system's device list; Windows: a device's state.
        DeviceListChanged,
        /// macOS: the device list, now without the first device the watch listens to, which
        /// is still plugged; Windows: a device removed.
        FirstDeviceUnlisted,
        /// macOS: the device list, with that device again; Windows: a device added.
        FirstDeviceListedAgain,
        /// The default input (Windows: for communications).
        DefaultInputChanged,
        /// The default output (Windows: for the console).
        DefaultOutputChanged,
        /// A default a call does not follow. macOS: the output for alerts; Windows: the output
        /// for multimedia.
        DefaultOutputForMediaChanged,
        /// macOS: a device's nominal sample rate; Windows: a device's engine format.
        SampleRateChanged,
        /// A property the watch has no use for. macOS: whether a device runs somewhere;
        /// Windows: a device's friendly name.
        UnrelatedPropertyChanged,
    }

    unsafe extern "C++" {
        include!("livekit/audio_device_watch.h");

        type AudioDeviceWatch;

        fn create_audio_device_watch(
            callback: Box<AudioDeviceWatchCallbackWrapper>,
        ) -> UniquePtr<AudioDeviceWatch>;
        /// Raises `notices` and returns once whatever they tell has been told.
        fn raise_for_test(self: &AudioDeviceWatch, notices: &[AudioSystemNotice]);
        /// Raises `notices` from the watch's own thread and returns at once.
        fn raise_later_for_test(self: &AudioDeviceWatch, notices: &[AudioSystemNotice]);
        /// The platforms' listening states alive in the process.
        fn live_audio_device_watch_count() -> usize;
        /// Listeners the system accepted and has not given back yet.
        fn live_audio_device_listener_count() -> usize;
        /// What the system may still hold of the watches, whatever its answers said: on macOS
        /// each watch's listener block and dispatch queue, which the system may let go of after
        /// the watch is destroyed; nothing on Windows.
        fn live_audio_device_system_hold_count() -> usize;
        /// Watches whose destruction has begun and not ended; once one counts here, it starts
        /// no delivery.
        fn stopping_audio_device_watch_count() -> usize;
    }

    extern "Rust" {
        type AudioDeviceWatchCallbackWrapper;

        fn on_change(
            self: &AudioDeviceWatchCallbackWrapper,
            change: AudioDeviceChange,
            is_raised_for_test: bool,
        );
    }
}

// SAFETY: `raise_for_test` and `raise_later_for_test` hand the notices to the watch's serial
// dispatch queue (macOS) or to a call that takes the notification client's mutex (Windows), so
// `&AudioDeviceWatch` may be used from several threads at once. Destruction may run on any thread
// other than the delivering one: on macOS it waits on the queue with `dispatch_sync` from off the
// queue, and on Windows it joins the watch's own COM thread, which did every CoInitializeEx and
// CoUninitialize, so no apartment of the caller's is touched. A drop on the delivering thread
// aborts through `RTC_CHECK` instead of deadlocking.
unsafe impl Send for ffi::AudioDeviceWatch {}
// SAFETY: see `Send` above.
unsafe impl Sync for ffi::AudioDeviceWatch {}

/// The Rust side of a watch's callback, owned by the C++ watch until it is destroyed.
pub struct AudioDeviceWatchCallbackWrapper {
    callback: Box<dyn Fn(ffi::AudioDeviceChange, bool) + Send + Sync>,
}

impl AudioDeviceWatchCallbackWrapper {
    /// `callback` takes the change and whether a test raised it.
    pub fn new(callback: Box<dyn Fn(ffi::AudioDeviceChange, bool) + Send + Sync>) -> Self {
        Self { callback }
    }

    fn on_change(&self, change: ffi::AudioDeviceChange, is_raised_for_test: bool) {
        (self.callback)(change, is_raised_for_test)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{
        atomic::{AtomicUsize, Ordering},
        Arc,
    };

    #[test]
    fn test_audio_device_watch_bridge() {
        let heard = Arc::new(AtomicUsize::new(0));
        let counter = heard.clone();
        let watch = ffi::create_audio_device_watch(Box::new(AudioDeviceWatchCallbackWrapper::new(
            Box::new(move |_, is_raised_for_test| {
                if is_raised_for_test {
                    counter.fetch_add(1, Ordering::SeqCst);
                }
            }),
        )));
        if cfg!(any(target_os = "macos", target_os = "windows")) {
            let watch = watch.as_ref().expect("a watch on this system");
            watch.raise_for_test(&[ffi::AudioSystemNotice::SampleRateChanged]);
            assert_eq!(heard.load(Ordering::SeqCst), 1);
        } else {
            assert!(watch.is_null());
        }
    }
}
