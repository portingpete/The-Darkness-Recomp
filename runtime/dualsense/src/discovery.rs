//! Device scans may take tens of milliseconds. Keep them away from live HID
//! reads; only owned path snapshots cross back to the native input worker.
use std::{
    ffi::CString,
    io,
    sync::{
        mpsc::{self, Sender},
        Arc, Mutex,
    },
    thread,
    time::Duration,
};

pub(crate) struct Discovery {
    // A paused input worker needs the newest complete enumeration. An
    // empty scan means disconnected, while a failed scan publishes nothing.
    updates: Arc<Mutex<Option<Vec<CString>>>>,
    // Dropping the sender interrupts the worker's wait. A scan already inside
    // Windows may finish later; it owns no Context, game memory or I/O handles.
    _stop: Sender<()>,
    _worker: thread::JoinHandle<()>,
}
impl Discovery {
    pub(crate) fn spawn(
        mut refresh: impl FnMut() -> Option<Vec<CString>> + Send + 'static,
        interval: Duration,
    ) -> io::Result<Self> {
        let updates = Arc::new(Mutex::new(None));
        let publish = Arc::clone(&updates);
        let (stop, stopped) = mpsc::channel();
        let worker = thread::Builder::new()
            .name("DualSense discovery".into())
            .spawn(move || {
                while let Err(mpsc::RecvTimeoutError::Timeout) = stopped.recv_timeout(interval) {
                    if let Some(paths) = refresh() {
                        // Keep enumeration and dropping replaced paths outside the lock.
                        let previous = publish.lock().unwrap().replace(paths);
                        drop(previous);
                    }
                }
            })?;
        Ok(Self {
            updates,
            _stop: stop,
            _worker: worker,
        })
    }
    pub(crate) fn latest(&self) -> Option<Vec<CString>> {
        self.updates.try_lock().ok()?.take()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn scan_before_poll(scans: Vec<Option<Vec<CString>>>) -> Option<Vec<CString>> {
        // Wait for the *next* refresh to begin, proving every programmed scan
        // has completed. No device I/O or timing assumptions about HID polling.
        let (done, complete) = mpsc::channel();
        let (release, wait) = mpsc::channel();
        let mut scans = scans.into_iter();
        let discovery = Discovery::spawn(
            move || {
                if let Some(paths) = scans.next() {
                    return paths;
                }
                let _ = done.send(());
                let _ = wait.recv();
                None
            },
            Duration::from_millis(1),
        )
        .unwrap();
        complete.recv_timeout(Duration::from_secs(2)).unwrap();
        let paths = discovery.latest();
        assert!(discovery.latest().is_none());
        let _ = release.send(());
        paths
    }
    #[test]
    fn newer_scan_supersedes_an_unread_empty_list() {
        let pad = CString::new("connected").unwrap();
        assert_eq!(
            scan_before_poll(vec![Some(vec![]), Some(vec![pad.clone()])]),
            Some(vec![pad])
        );
    }
    #[test]
    fn removal_supersedes_an_unread_device_list() {
        let pad = CString::new("removed").unwrap();
        assert_eq!(
            scan_before_poll(vec![Some(vec![pad]), Some(vec![])]),
            Some(vec![])
        );
    }
    #[test]
    fn failed_scan_keeps_the_last_complete_result() {
        let pad = CString::new("replaced").unwrap();
        assert_eq!(
            scan_before_poll(vec![
                Some(vec![CString::new("old").unwrap()]),
                Some(vec![pad.clone()]),
                None,
            ]),
            Some(vec![pad])
        );
        assert_eq!(scan_before_poll(vec![None]), None);
    }
    #[test]
    fn polling_does_not_wait_for_publication() {
        let discovery = Discovery::spawn(|| None, Duration::from_secs(5)).unwrap();
        let updates = Arc::clone(&discovery.updates);
        let held = updates.lock().unwrap();
        let (sent, received) = mpsc::channel();
        let poller = thread::spawn(move || sent.send(discovery.latest()).unwrap());
        let result = received.recv_timeout(Duration::from_millis(500));
        drop(held);
        poller.join().unwrap();
        assert!(result.unwrap().is_none());
    }
    #[test]
    fn pending_scan_never_blocks_snapshot_or_context_shutdown() {
        let (entered, entry) = mpsc::channel();
        let (release, released) = mpsc::channel();
        let (finished, finish) = mpsc::channel();
        let discovery = Discovery::spawn(
            move || {
                let _ = entered.send(());
                let _ = released.recv();
                let _ = finished.send(());
                Some(vec![CString::new("test-pad").unwrap()])
            },
            Duration::from_millis(1),
        )
        .unwrap();
        entry.recv_timeout(Duration::from_secs(2)).unwrap();
        let (polled, poll) = mpsc::channel();
        let consumer = thread::spawn(move || {
            let empty = discovery.latest().is_none();
            drop(discovery);
            let _ = polled.send(empty);
        });
        let result = poll.recv_timeout(Duration::from_millis(100));
        let _ = release.send(());
        consumer.join().unwrap();
        finish.recv_timeout(Duration::from_secs(2)).unwrap();
        assert_eq!(result.unwrap(), true);
    }
    #[test]
    fn new_paths_arrive_without_a_scan_on_the_consumer() {
        let discovery = Discovery::spawn(
            || Some(vec![CString::new("new-pad").unwrap()]),
            Duration::from_millis(1),
        )
        .unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        loop {
            if let Some(paths) = discovery.latest() {
                assert_eq!(paths, vec![CString::new("new-pad").unwrap()]);
                break;
            }
            assert!(std::time::Instant::now() < deadline);
            thread::sleep(Duration::from_millis(1));
        }
    }
}
