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

use cxx::UniquePtr;
use webrtc_sys::audio_device_watch::{self as sys_watch, ffi as sys_ffi};

/// What the system said changed among its sound devices.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AudioDeviceChange {
    /// A device was added or removed, or became available or unavailable.
    Devices,
    /// The system's default input changed.
    DefaultInput,
    /// The system's default output changed.
    DefaultOutput,
    /// A device changed format: a Bluetooth headset switching profile, a headphone jack.
    Format,
}

impl From<sys_ffi::AudioDeviceChange> for AudioDeviceChange {
    fn from(value: sys_ffi::AudioDeviceChange) -> Self {
        match value {
            sys_ffi::AudioDeviceChange::DefaultInput => Self::DefaultInput,
            sys_ffi::AudioDeviceChange::DefaultOutput => Self::DefaultOutput,
            sys_ffi::AudioDeviceChange::Format => Self::Format,
            // cxx enums are open; anything else is read as a change of the list.
            _ => Self::Devices,
        }
    }
}

impl From<AudioDeviceChange> for sys_ffi::AudioDeviceChange {
    fn from(value: AudioDeviceChange) -> Self {
        match value {
            AudioDeviceChange::Devices => Self::Devices,
            AudioDeviceChange::DefaultInput => Self::DefaultInput,
            AudioDeviceChange::DefaultOutput => Self::DefaultOutput,
            AudioDeviceChange::Format => Self::Format,
        }
    }
}

/// Hears from the system about its sound devices until dropped.
///
/// It needs no [`PeerConnectionFactory`](crate::peer_connection_factory::PeerConnectionFactory)
/// and no call: it listens to CoreAudio on macOS and to the MMDevice API on Windows. One plug
/// may bring several changes. Once dropping begins no callback starts; `drop` waits for one
/// already running, so no callback runs after `drop` returns.
pub struct AudioDeviceWatch {
    sys_handle: UniquePtr<sys_ffi::AudioDeviceWatch>,
}

impl AudioDeviceWatch {
    /// Starts watching, or `None` on systems other than macOS and Windows, or when the system
    /// refused the listener.
    ///
    /// `on_change` runs on a thread of the watch's own, one call at a time. It must return
    /// quickly and must not panic or drop this watch: either aborts the process. Since dropping
    /// the watch waits for a running `on_change`, it must not block on anything the thread that
    /// drops the watch may hold, such as a lock or a full bounded channel: hand the change on
    /// through a channel that never blocks.
    pub fn start(on_change: impl Fn(AudioDeviceChange) + Send + Sync + 'static) -> Option<Self> {
        Self::start_with(Box::new(move |change, _| on_change(change.into())))
    }

    fn start_with(
        on_change: Box<dyn Fn(sys_ffi::AudioDeviceChange, bool) + Send + Sync>,
    ) -> Option<Self> {
        let wrapper = sys_watch::AudioDeviceWatchCallbackWrapper::new(on_change);
        let sys_handle = sys_ffi::create_audio_device_watch(Box::new(wrapper));
        if sys_handle.is_null() {
            return None;
        }
        Some(Self { sys_handle })
    }

    /// Raises the notification by which the system tells `change`, through the entry point the
    /// system calls, and returns once the callback has run.
    #[doc(hidden)]
    pub fn post_change_for_test(&self, change: AudioDeviceChange) {
        let notice = match change {
            AudioDeviceChange::Devices => sys_ffi::AudioSystemNotice::DeviceListChanged,
            AudioDeviceChange::DefaultInput => sys_ffi::AudioSystemNotice::DefaultInputChanged,
            AudioDeviceChange::DefaultOutput => sys_ffi::AudioSystemNotice::DefaultOutputChanged,
            AudioDeviceChange::Format => sys_ffi::AudioSystemNotice::SampleRateChanged,
        };
        self.sys_handle.raise_for_test(&[notice]);
    }
}

impl std::fmt::Debug for AudioDeviceWatch {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("AudioDeviceWatch").finish_non_exhaustive()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{mpsc, Arc, Mutex};
    use std::time::{Duration, Instant};
    #[cfg(any(target_os = "macos", target_os = "windows"))]
    use {
        std::sync::atomic::{AtomicBool, Ordering},
        sys_ffi::AudioSystemNotice as Notice,
        AudioDeviceChange::*,
    };

    // The counts are process-wide, so the tests that start watches run one at a time.
    static WATCH_TESTS: Mutex<()> = Mutex::new(());

    // Only so that a hang fails the test instead of the whole run.
    #[cfg(any(target_os = "macos", target_os = "windows"))]
    const HANG: Duration = Duration::from_secs(60);

    fn hold_watch_tests() -> std::sync::MutexGuard<'static, ()> {
        WATCH_TESTS.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    fn live_watches() -> usize {
        sys_ffi::live_audio_device_watch_count()
    }

    fn live_listeners() -> usize {
        sys_ffi::live_audio_device_listener_count()
    }

    /// Waits until the system let go of every listener block and queue it held beyond
    /// `baseline`; it may do so a little after the watch is gone.
    #[cfg(any(target_os = "macos", target_os = "windows"))]
    fn wait_for_system_holds(baseline: usize) {
        let deadline = Instant::now() + HANG;
        while sys_ffi::live_audio_device_system_hold_count() != baseline {
            assert!(Instant::now() < deadline, "the system kept a listener block or queue");
            std::thread::yield_now();
        }
    }

    #[cfg(any(target_os = "macos", target_os = "windows"))]
    type Heard = Arc<Mutex<Vec<AudioDeviceChange>>>;

    /// A watch whose callback keeps only what the test raised, so a change the system makes
    /// meanwhile, such as a Bluetooth headset switching profile, leaves the test alone.
    #[cfg(any(target_os = "macos", target_os = "windows"))]
    fn watch_what_is_raised() -> (AudioDeviceWatch, Heard) {
        let heard = Heard::default();
        let sink = heard.clone();
        let watch = AudioDeviceWatch::start_with(Box::new(move |change, is_raised_for_test| {
            if is_raised_for_test {
                sink.lock().unwrap().push(change.into());
            }
        }))
        .expect("a watch on this system");
        (watch, heard)
    }

    #[cfg(any(target_os = "macos", target_os = "windows"))]
    fn taken(heard: &Heard) -> Vec<AudioDeviceChange> {
        std::mem::take(&mut *heard.lock().unwrap())
    }

    #[cfg(any(target_os = "macos", target_os = "windows"))]
    #[test]
    fn a_change_posted_for_a_test_is_told_once() {
        let _serial = hold_watch_tests();
        let (watch, heard) = watch_what_is_raised();

        for change in [Devices, DefaultInput, DefaultOutput, Format] {
            watch.post_change_for_test(change);
            assert_eq!(taken(&heard), [change]);
        }
    }

    #[cfg(target_os = "macos")]
    #[test]
    fn one_notification_carrying_several_properties_tells_each_change_once() {
        let _serial = hold_watch_tests();
        let (watch, heard) = watch_what_is_raised();

        watch.sys_handle.raise_for_test(&[
            Notice::DeviceListChanged,
            Notice::DefaultInputChanged,
            Notice::DeviceListChanged,
            Notice::SampleRateChanged,
        ]);

        assert_eq!(taken(&heard), [Devices, DefaultInput, Format]);
    }

    #[cfg(target_os = "windows")]
    #[test]
    fn each_notification_tells_its_change() {
        let _serial = hold_watch_tests();
        let (watch, heard) = watch_what_is_raised();

        watch.sys_handle.raise_for_test(&[
            Notice::DeviceListChanged,
            Notice::DefaultInputChanged,
            Notice::FirstDeviceUnlisted,
            Notice::FirstDeviceListedAgain,
            Notice::SampleRateChanged,
            Notice::DefaultOutputChanged,
        ]);

        assert_eq!(taken(&heard), [Devices, DefaultInput, Devices, Devices, Format, DefaultOutput]);
    }

    #[cfg(any(target_os = "macos", target_os = "windows"))]
    #[test]
    fn a_default_or_a_property_a_call_does_not_follow_tells_nothing() {
        let _serial = hold_watch_tests();
        let (watch, heard) = watch_what_is_raised();

        watch.sys_handle.raise_for_test(&[Notice::DefaultOutputForMediaChanged]);
        watch.sys_handle.raise_for_test(&[Notice::UnrelatedPropertyChanged]);
        watch.sys_handle.raise_for_test(&[
            Notice::DefaultOutputForMediaChanged,
            Notice::UnrelatedPropertyChanged,
        ]);

        assert_eq!(taken(&heard), []);
    }

    // On macOS the device stays plugged: the watch is only told that the system no longer lists
    // it, so it removes that device's listeners from inside its own queue, as on a real unplug.
    #[cfg(any(target_os = "macos", target_os = "windows"))]
    #[test]
    fn a_device_no_longer_listed_is_no_longer_listened_to_until_it_is_listed_again() {
        let _serial = hold_watch_tests();
        let (watch, heard) = watch_what_is_raised();
        let listening = live_listeners();

        watch.sys_handle.raise_for_test(&[Notice::FirstDeviceUnlisted]);
        assert_eq!(taken(&heard), [Devices]);
        let unlisted = live_listeners();
        watch.sys_handle.raise_for_test(&[Notice::FirstDeviceListedAgain]);
        assert_eq!(taken(&heard), [Devices]);

        if cfg!(target_os = "macos") {
            // A Mac always lists a device with a sample rate: its own speakers, at least.
            assert!(unlisted < listening, "{unlisted} listeners left of {listening}");
        }
        assert_eq!(live_listeners(), listening);
    }

    #[cfg(any(target_os = "macos", target_os = "windows"))]
    #[test]
    fn dropping_the_watch_releases_its_callback() {
        let _serial = hold_watch_tests();
        let held = Arc::new(());
        let weak = Arc::downgrade(&held);
        let watch = AudioDeviceWatch::start(move |_| {
            let _ = &held;
        })
        .expect("a watch on this system");
        watch.post_change_for_test(Devices);
        assert!(weak.upgrade().is_some());

        drop(watch);

        assert!(weak.upgrade().is_none(), "the callback outlived its watch");
    }

    #[cfg(any(target_os = "macos", target_os = "windows"))]
    #[test]
    fn watches_started_and_dropped_again_and_again_leave_none_behind() {
        let _serial = hold_watch_tests();
        let baseline = (live_watches(), live_listeners());
        let holds = sys_ffi::live_audio_device_system_hold_count();
        let held = Arc::new(());
        for _ in 0..50 {
            let captured = held.clone();
            let watch = AudioDeviceWatch::start(move |_| {
                let _ = &captured;
            })
            .expect("a watch on this system");
            assert_eq!(live_watches(), baseline.0 + 1);
            assert!(live_listeners() > baseline.1, "the system took no listener");
            if cfg!(target_os = "macos") {
                assert!(sys_ffi::live_audio_device_system_hold_count() > holds);
            }
            watch.post_change_for_test(Format);
            watch.sys_handle.raise_for_test(&[Notice::FirstDeviceUnlisted]);
            drop(watch);
            assert_eq!(
                (live_watches(), live_listeners()),
                baseline,
                "a watch's listening outlived it"
            );
            wait_for_system_holds(holds);
        }

        assert_eq!(Arc::strong_count(&held), 1, "a callback outlived its watch");
    }

    #[cfg(any(target_os = "macos", target_os = "windows"))]
    #[test]
    fn a_watch_dropped_on_another_thread_right_after_a_change_never_hangs() {
        let _serial = hold_watch_tests();
        let baseline = (live_watches(), live_listeners());
        let (done, finished) = mpsc::channel();
        std::thread::spawn(move || {
            for _ in 0..20 {
                let watch = AudioDeviceWatch::start(|_| {}).expect("a watch on this system");
                watch.post_change_for_test(DefaultOutput);
                watch.sys_handle.raise_later_for_test(&[Notice::DeviceListChanged]);
                std::thread::spawn(move || drop(watch)).join().expect("the drop panicked");
            }
            done.send(()).expect("the test stopped waiting");
        });

        finished.recv_timeout(HANG).expect("dropping a watch hung");
        assert_eq!((live_watches(), live_listeners()), baseline);
    }

    #[cfg(any(target_os = "macos", target_os = "windows"))]
    #[test]
    fn dropping_waits_for_the_change_being_told_and_tells_none_queued_behind_it() {
        let _serial = hold_watch_tests();
        let (started, has_started) = mpsc::channel();
        let (release, released) = mpsc::channel::<()>();
        let released = Mutex::new(released);
        let has_dropped = Arc::new(AtomicBool::new(false));
        let told = Arc::new(Mutex::new(Vec::new()));
        let watch = {
            let has_dropped = has_dropped.clone();
            let told = told.clone();
            AudioDeviceWatch::start_with(Box::new(move |change, is_raised_for_test| {
                if !is_raised_for_test {
                    return;
                }
                let _ = started.send(());
                // Returns once the test drops `release`.
                let _ = released.lock().unwrap().recv();
                told.lock().unwrap().push((change.into(), has_dropped.load(Ordering::SeqCst)));
            }))
            .expect("a watch on this system")
        };

        watch.sys_handle.raise_later_for_test(&[Notice::DefaultInputChanged]);
        has_started.recv_timeout(HANG).expect("the change was never told");
        watch.sys_handle.raise_later_for_test(&[Notice::DefaultOutputChanged]);
        let stopping = sys_ffi::stopping_audio_device_watch_count();
        let (dropped, has_returned) = mpsc::channel();
        let dropping = {
            let has_dropped = has_dropped.clone();
            std::thread::spawn(move || {
                drop(watch);
                has_dropped.store(true, Ordering::SeqCst);
                let _ = dropped.send(());
            })
        };
        let deadline = Instant::now() + HANG;
        while sys_ffi::stopping_audio_device_watch_count() == stopping {
            assert!(Instant::now() < deadline, "the drop never began");
            std::thread::yield_now();
        }
        drop(release);

        has_returned.recv_timeout(HANG).expect("dropping the watch hung");
        dropping.join().expect("the drop panicked");
        assert_eq!(
            *told.lock().unwrap(),
            [(DefaultInput, false)],
            "a change was told after the drop returned, or one queued behind it was told"
        );
    }

    #[cfg(not(any(target_os = "macos", target_os = "windows")))]
    #[test]
    fn no_watch_where_the_system_tells_nothing() {
        let _serial = hold_watch_tests();
        let held = Arc::new(());
        let weak = Arc::downgrade(&held);

        let watch = AudioDeviceWatch::start(move |_| {
            let _ = &held;
        });

        assert!(watch.is_none());
        assert!(weak.upgrade().is_none(), "the refused callback was kept");
        assert_eq!((live_watches(), live_listeners()), (0, 0));
    }

    // Manual: run with `--ignored --nocapture`, then plug and unplug a headset, change the
    // default input or output, or switch a Bluetooth headset between music and calls.
    #[test]
    #[ignore = "needs someone to plug a device"]
    fn prints_what_the_system_says_while_a_device_is_plugged() {
        let _serial = hold_watch_tests();
        let (heard, changes) = mpsc::channel();
        let _watch = AudioDeviceWatch::start(move |change| {
            let _ = heard.send(change);
        })
        .expect("a watch on this system");
        println!("Listening for 30 seconds.");
        let deadline = Instant::now() + Duration::from_secs(30);
        while let Some(left) = deadline.checked_duration_since(Instant::now()) {
            match changes.recv_timeout(left) {
                Ok(change) => println!("{change:?}"),
                Err(_) => break,
            }
        }
    }
}
