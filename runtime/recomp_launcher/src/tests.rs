use super::*;
use std::ffi::CString;
#[cfg(windows)]
use std::io;
use std::io::{BufRead, BufReader};

#[test]
fn only_local_known_endpoint_formats() {
    assert!(channel::local_pipe(
        r"\\.\pipe\RecompLauncher-8705f004457a3f42"
    ));
    assert!(channel::local_socket(
        "/tmp/RecompLauncher/8705f004457a.sock"
    ));
    assert!(!channel::local_pipe(
        r"\\host\pipe\RecompLauncher-8705f004457a3f42"
    ));
    assert!(!channel::local_pipe(
        r"\\.\pipe\RecompLauncher-0123456789abc..\f"
    ));
    assert!(!channel::local_socket(
        "/tmp/../RecompLauncher/8705f004457a.sock"
    ));
    assert!(!channel::local_socket("/tmp/8705f004457a.sock"));
    assert!(!channel::local_socket("tcp:8000:bad"));
}

#[test]
fn json_is_a_single_line_and_unicode_is_preserved() {
    let mut text = String::new();
    quoted(&mut text, "Ä你好🔑\r\n\t\"\\");
    assert_eq!(text, "\"Ä你好🔑\\u000d\\u000a\\u0009\\\"\\\\\"");
    text.clear();
    quoted(&mut text, &"❄".repeat(203));
    assert_eq!(text.chars().count(), 202);
}

#[test]
fn short_writes_resume_at_the_right_byte() {
    let mut buf = [0; 3];
    let mut rest = &mut buf[..];
    let mut offset = 0;
    assert!(!channel::advance(&mut rest, b"abcdef", &mut offset).unwrap());
    assert!(!channel::advance(&mut rest, b"abcdef", &mut offset).unwrap());
    assert_eq!(offset, 3);
    assert_eq!(&buf, b"abc");
    let mut rest = &mut buf[..];
    assert!(channel::advance(&mut rest, b"abcdef", &mut offset).unwrap());
    assert_eq!(&buf, b"def");
}

#[test]
fn repeated_loads_are_bounded_and_keep_event_order() {
    let mut msgs = Messages {
        pending: VecDeque::new(),
        casual: false,
    };
    for frame in 1..=10000 {
        msgs.push(Event::Loaded(frame));
    }
    msgs.push(Event::Casual);
    msgs.push(Event::Casual);
    msgs.push(Event::Native(3, false));
    msgs.push(Event::Loaded(10500));
    assert_eq!(msgs.pending.len(), 4);
    assert!(matches!(msgs.pending[0], Event::Loaded(10000)));
    assert!(matches!(msgs.pending[1], Event::Casual));
    assert!(matches!(msgs.pending[2], Event::Native(3, false)));
    assert!(matches!(msgs.pending[3], Event::Loaded(10500)));
}

#[cfg(windows)]
fn local_listener(slot: u8) -> (String, impl FnOnce() -> std::fs::File) {
    use std::os::windows::io::{AsRawHandle, FromRawHandle, RawHandle};
    extern "system" {
        fn CreateNamedPipeW(
            name: *const u16,
            access: u32,
            mode: u32,
            instances: u32,
            out_bytes: u32,
            in_bytes: u32,
            timeout: u32,
            security: *const u8,
        ) -> RawHandle;
        fn ConnectNamedPipe(pipe: RawHandle, overlapped: *mut u8) -> i32;
    }
    let name = format!(
        r"\\.\pipe\RecompLauncher-{:014x}{slot:02x}",
        std::process::id()
    );
    let wide = name
        .encode_utf16()
        .chain(std::iter::once(0))
        .collect::<Vec<_>>();
    // First instance and local clients only. This can never attach to a real launcher.
    let handle = unsafe {
        CreateNamedPipeW(
            wide.as_ptr(),
            0x80003,
            8,
            1,
            4096,
            4096,
            0,
            std::ptr::null(),
        )
    };
    assert_ne!(handle as isize, -1, "{}", io::Error::last_os_error());
    let f = unsafe { std::fs::File::from_raw_handle(handle) };
    (name, move || {
        if unsafe { ConnectNamedPipe(f.as_raw_handle(), std::ptr::null_mut()) } == 0 {
            assert_eq!(io::Error::last_os_error().raw_os_error(), Some(535));
        }
        f
    })
}

#[cfg(unix)]
fn local_listener(slot: u8) -> (String, impl FnOnce() -> std::os::unix::net::UnixStream) {
    listener_in(&std::env::temp_dir(), slot)
}

#[cfg(unix)]
fn listener_in(
    temp: &std::path::Path,
    slot: u8,
) -> (String, impl FnOnce() -> std::os::unix::net::UnixStream) {
    use std::os::unix::fs::DirBuilderExt;

    // macOS has 104 bytes, including the NUL, for the entire socket path.
    // Keep the launcher's endpoint format and use a short private directory
    // when a build or test runner supplies a long TMPDIR.
    const SOCKET: &str = "RecompLauncher/0123456789ab.sock";
    let mut base = temp;
    let name = |n| format!("dr{}-{slot}-{n}", std::process::id());
    let longest = base.join(name(31)).join(SOCKET);
    if !longest
        .to_str()
        .is_some_and(|s| s.len() < 104 && channel::local_socket(s))
    {
        base = std::path::Path::new("/tmp");
    }
    let dir = (0..32)
        .find_map(|n| {
            let dir = base.join(name(n));
            match std::fs::DirBuilder::new().mode(0o700).create(&dir) {
                Ok(()) => Some(dir),
                Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => None,
                Err(e) => panic!("could not create test socket directory: {e}"),
            }
        })
        .expect("no unused test socket directory");
    std::fs::create_dir(dir.join("RecompLauncher")).unwrap();
    let path = dir.join(SOCKET);
    let listener = std::os::unix::net::UnixListener::bind(&path).unwrap();
    (path.to_str().unwrap().to_string(), move || {
        let stream = listener.accept().unwrap().0;
        std::fs::remove_file(&path).unwrap();
        std::fs::remove_dir(path.parent().unwrap()).unwrap();
        std::fs::remove_dir(dir).unwrap();
        stream
    })
}

#[cfg(unix)]
#[test]
fn a_long_temp_path_still_allows_a_local_launcher_connection() {
    let temp = std::env::temp_dir().join("long".repeat(40));
    let (name, accept) = listener_in(&temp, 2);
    assert!(name.len() < 104);
    let _client = channel::connect(&name).unwrap();
    let _server = accept();
    assert!(!std::path::Path::new(&name).exists());
}

#[test]
fn native_session_sends_catalog_old_and_new_unlocks_and_game_events() {
    let (name, accept) = local_listener(0);
    std::env::set_var("RL_SESSION", name);
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        for line in BufReader::new(accept()).lines() {
            if tx.send(line.unwrap()).is_err() {
                break;
            }
        }
    });
    let title = CString::new("Café \"two\"").unwrap();
    // Larger than the Windows listener's pipe buffer. The client must resume
    // a short write before any earlier or newly committed achievement.
    let desc = CString::new(format!("Line\nbreak{}", " ".repeat(8192))).unwrap();
    let items = [1u32, 3].map(|id| Entry {
        id,
        gamerscore: 15,
        title: title.as_ptr(),
        description: desc.as_ptr(),
        unlocked_at: if id == 1 { 1234 } else { 0 },
    });
    assert!(unsafe { dark_rl_start(items.as_ptr(), items.len(), false) });
    drop(title);
    drop(desc);
    let read = || rx.recv_timeout(Duration::from_secs(5)).unwrap();
    assert_eq!(read(), HELLO.trim_end());
    let catalog = read();
    assert!(catalog.starts_with("{\"t\":\"native_list\",\"achievements\":["));
    assert_eq!(catalog.matches("\"title\":\"Café \\\"two\\\"\"").count(), 2);
    assert_eq!(
        catalog
            .matches("\"description\":\"Line\\u000abreak ")
            .count(),
        2
    );
    assert_eq!(read(), "{\"t\":\"native\",\"id\":1,\"earlier\":true}");
    dark_rl_save_loaded(428);
    dark_rl_casual();
    dark_rl_casual();
    dark_rl_unlock(3);
    dark_rl_stop();
    assert_eq!(read(), "{\"t\":\"save_loaded\",\"frame\":428}");
    assert_eq!(read(), CASUAL.trim_end());
    assert_eq!(read(), "{\"t\":\"native\",\"id\":3,\"earlier\":false}");
    assert!(rx.recv_timeout(Duration::from_secs(2)).is_err());
    std::env::remove_var("RL_SESSION");
}

#[cfg(unix)]
#[test]
fn reconnect_restarts_hello_and_resends_queued_events_in_order() {
    let (name, accept) = local_listener(1);
    let (tx, rx) = mpsc::channel();
    let catalog = "{\"t\":\"native_list\",\"achievements\":[]}\n";
    let worker_name = name.clone();
    let handle = thread::spawn(move || {
        worker(
            worker_name,
            catalog.to_string(),
            Messages {
                pending: VecDeque::new(),
                casual: false,
            },
            rx,
        );
    });
    {
        let mut first = BufReader::new(accept());
        let mut hello = String::new();
        first.read_line(&mut hello).unwrap();
        assert_eq!(hello, HELLO);
    }
    let (new_name, reconnect) = local_listener(1);
    assert_eq!(name, new_name);
    tx.send(Event::Loaded(77)).unwrap();
    tx.send(Event::Native(42, false)).unwrap();
    let (results, lines) = mpsc::channel();
    thread::spawn(move || {
        for line in BufReader::new(reconnect()).lines() {
            if results.send(line.unwrap()).is_err() {
                break;
            }
        }
    });
    let read = || lines.recv_timeout(Duration::from_secs(5)).unwrap();
    assert_eq!(read(), HELLO.trim_end());
    assert_eq!(read(), catalog.trim_end());
    assert_eq!(read(), Event::Loaded(77).line().trim_end());
    assert_eq!(read(), Event::Native(42, false).line().trim_end());
    tx.send(Event::Stop).unwrap();
    handle.join().unwrap();
}
