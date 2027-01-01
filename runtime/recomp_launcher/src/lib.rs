//! RecompAchievements format 1, native Xbox 360 achievements only.
//! A disabled launcher session has no worker and does not touch the profile.
mod channel;

use std::collections::VecDeque;
use std::ffi::{c_char, CStr};
use std::fmt::Write;
use std::sync::{mpsc, Mutex, OnceLock};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

const HELLO: &str = "{\"t\":\"hello\",\"sdk\":1,\"console\":\"x360\",\"memory\":false,\"game\":\"the-darkness-recomp\"}\n";
const CASUAL: &str = "{\"t\":\"casual\",\"reason\":\"developer tools or scripted input\"}\n";
const RETRY: Duration = Duration::from_secs(2);
const TICK: Duration = Duration::from_millis(25);

#[repr(C)]
pub struct Entry {
    id: u32,
    gamerscore: u32,
    title: *const c_char,
    description: *const c_char,
    unlocked_at: u64,
}

fn quoted(out: &mut String, value: &str) {
    out.push('"');
    // Matches the launcher's display limit; never split a UTF-8 character.
    for ch in value.chars().take(200) {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\0'..='\x1f' => {
                let _ = write!(out, "\\u{:04x}", ch as u32);
            }
            _ => out.push(ch),
        }
    }
    out.push('"');
}

enum Event {
    Native(u32, bool),
    Loaded(u64),
    Casual,
    Stop,
}

impl Event {
    fn line(&self) -> String {
        match self {
            Self::Native(id, earlier) => {
                format!("{{\"t\":\"native\",\"id\":{id},\"earlier\":{earlier}}}\n")
            }
            Self::Loaded(frame) => format!("{{\"t\":\"save_loaded\",\"frame\":{frame}}}\n"),
            Self::Casual => CASUAL.to_string(),
            Self::Stop => String::new(),
        }
    }
}

// Only one pending load is relevant between two unlocks. The game's finite
// catalogue bounds the backlog even if the launcher stays offline indefinitely.
struct Messages {
    pending: VecDeque<Event>,
    casual: bool,
}

impl Messages {
    fn push(&mut self, event: Event) {
        match event {
            Event::Casual if self.casual => return,
            Event::Casual => self.casual = true,
            Event::Loaded(_) if matches!(self.pending.back(), Some(Event::Loaded(_))) => {
                self.pending.pop_back();
            }
            _ => {}
        }
        self.pending.push_back(event);
    }
}

fn worker(endpoint: String, catalog: String, mut events: Messages, rx: mpsc::Receiver<Event>) {
    let intro = [HELLO, &catalog].concat();
    let mut stream = None;
    let mut next = Instant::now();
    // Keep the current line out of the coalescing queue. A checkpoint read
    // while a previous save_loaded is half written must not replace it.
    let mut line = String::new();
    let mut sent = 0;
    let mut greeting = false;
    let mut stop_at = None;
    loop {
        if stream.is_none() && Instant::now() >= next {
            if let Ok(s) = channel::connect(&endpoint) {
                stream = Some(s);
                // Retry an interrupted line from byte zero after the new hello.
                sent = 0;
                greeting = true;
            } else {
                next = Instant::now() + RETRY;
            }
        }
        if let Some(connection) = &mut stream {
            let mut connected = channel::alive(connection);
            while connected {
                if !greeting && line.is_empty() {
                    let Some(event) = events.pending.pop_front() else {
                        break;
                    };
                    line = event.line();
                }
                let message = if greeting { &intro } else { &line };
                match channel::advance(connection, message.as_bytes(), &mut sent) {
                    Ok(true) => {
                        if !greeting {
                            line.clear();
                        }
                        greeting = false;
                        sent = 0;
                    }
                    Ok(false) => break,
                    Err(_) => connected = false,
                }
            }
            if !connected {
                stream = None;
                next = Instant::now() + RETRY;
            }
        }
        if let Some(deadline) = stop_at {
            if stream.is_none()
                || (!greeting && line.is_empty() && events.pending.is_empty())
                || Instant::now() >= deadline
            {
                return;
            }
            thread::sleep(Duration::from_millis(1));
            continue;
        }
        let wait = if stream.is_some() {
            TICK
        } else {
            next.saturating_duration_since(Instant::now())
        };
        match rx.recv_timeout(wait) {
            Ok(Event::Stop) | Err(mpsc::RecvTimeoutError::Disconnected) => {
                // Allow a slow local reader a short drain. Never wait for a
                // disconnected launcher to come back while exiting the game.
                stop_at = Some(Instant::now() + Duration::from_millis(75));
            }
            Ok(event) => events.push(event),
            Err(mpsc::RecvTimeoutError::Timeout) => {}
        }
    }
}
struct Session {
    tx: mpsc::Sender<Event>,
    handle: Mutex<Option<JoinHandle<()>>>,
}
static SESSION: OnceLock<Session> = OnceLock::new();

fn endpoint() -> String {
    std::env::var("RL_SESSION").unwrap_or_default()
}

// 0: standalone, 1: native IPC, 2: Proton (the launcher watches a progress file).
#[no_mangle]
pub extern "C" fn dark_rl_transport() -> u32 {
    let name = endpoint();
    if channel::local_socket(&name) {
        if cfg!(windows) {
            2
        } else {
            1
        }
    } else if cfg!(windows) && channel::local_pipe(&name) {
        1
    } else {
        0
    }
}

/// # Safety
/// entries must contain count readable records with valid NUL-terminated strings.
/// All fields are copied before returning to the host.
#[no_mangle]
pub unsafe extern "C" fn dark_rl_start(entries: *const Entry, count: usize, casual: bool) -> bool {
    if dark_rl_transport() != 1
        || entries.is_null()
        || !(1..=1000).contains(&count)
        || SESSION.get().is_some()
    {
        return false;
    }
    let mut catalog = String::from("{\"t\":\"native_list\",\"achievements\":[");
    let mut events = Messages {
        pending: VecDeque::new(),
        casual: false,
    };
    if casual {
        events.push(Event::Casual);
    }
    for (index, entry) in std::slice::from_raw_parts(entries, count)
        .iter()
        .enumerate()
    {
        if entry.title.is_null() || entry.description.is_null() {
            return false;
        }
        if index != 0 {
            catalog.push(',');
        }
        let _ = write!(
            catalog,
            "{{\"id\":{},\"gamerscore\":{},\"title\":",
            entry.id, entry.gamerscore
        );
        quoted(&mut catalog, &CStr::from_ptr(entry.title).to_string_lossy());
        catalog.push_str(",\"description\":");
        quoted(
            &mut catalog,
            &CStr::from_ptr(entry.description).to_string_lossy(),
        );
        catalog.push('}');
        if entry.unlocked_at != 0 {
            events.push(Event::Native(entry.id, true));
        }
    }
    catalog.push_str("]}\n");
    if catalog.len() >= 1 << 20 {
        return false;
    }
    let name = endpoint();
    let (tx, rx) = mpsc::channel();
    let Ok(handle) = thread::Builder::new()
        .name("RecompLauncher".into())
        .spawn(move || worker(name, catalog, events, rx))
    else {
        return false;
    };
    SESSION
        .set(Session {
            tx,
            handle: Mutex::new(Some(handle)),
        })
        .is_ok()
}

fn report(event: Event) {
    if let Some(s) = SESSION.get() {
        let _ = s.tx.send(event);
    }
}

#[no_mangle]
pub extern "C" fn dark_rl_unlock(id: u32) {
    report(Event::Native(id, false));
}
#[no_mangle]
pub extern "C" fn dark_rl_save_loaded(frame: u64) {
    report(Event::Loaded(frame));
}
#[no_mangle]
pub extern "C" fn dark_rl_casual() {
    report(Event::Casual);
}
#[no_mangle]
pub extern "C" fn dark_rl_stop() {
    let Some(s) = SESSION.get() else { return };
    let _ = s.tx.send(Event::Stop);
    let Ok(mut worker) = s.handle.lock() else {
        return;
    };
    if let Some(handle) = worker.take() {
        let until = Instant::now() + Duration::from_millis(100);
        while !handle.is_finished() && Instant::now() < until {
            thread::sleep(Duration::from_millis(1));
        }
        if handle.is_finished() {
            let _ = handle.join();
        }
    }
}

#[cfg(test)]
mod tests;
