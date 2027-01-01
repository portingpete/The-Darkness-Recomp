//! Local, launcher-owned endpoints only. No network or game memory access.
use std::io::{self, Read, Write};

#[cfg(windows)]
type Stream = std::fs::File;
#[cfg(unix)]
type Stream = std::os::unix::net::UnixStream;

pub fn local_socket(name: &str) -> bool {
    let Some((dir, file)) = name.rsplit_once('/') else {
        return false;
    };
    dir.starts_with('/')
        && dir.ends_with("/RecompLauncher")
        && !name.contains('\\')
        && !dir.split('/').any(|p| p == "..")
        && file
            .strip_suffix(".sock")
            .is_some_and(|id| id.len() == 12 && id.bytes().all(|c| c.is_ascii_hexdigit()))
}

pub fn local_pipe(name: &str) -> bool {
    name.strip_prefix(r"\\.\pipe\RecompLauncher-")
        .is_some_and(|id| id.len() == 16 && id.bytes().all(|c| c.is_ascii_hexdigit()))
}

#[cfg(windows)]
pub fn connect(name: &str) -> io::Result<Stream> {
    use std::os::windows::{fs::OpenOptionsExt, io::AsRawHandle};
    if !local_pipe(name) {
        return Err(io::ErrorKind::InvalidInput.into());
    }
    // OPEN_EXISTING, SECURITY_ANONYMOUS. The peer never gets an impersonation
    // token and cannot make us create an arbitrary filesystem entry.
    let pipe = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .security_qos_flags(0)
        .open(name)?;
    extern "system" {
        fn SetNamedPipeHandleState(
            pipe: *mut std::ffi::c_void,
            mode: *const u32,
            count: *const u32,
            timeout: *const u32,
        ) -> i32;
    }
    const PIPE_NOWAIT: u32 = 1;
    // SAFETY: pipe outlives the call and the two optional values are omitted.
    if unsafe {
        SetNamedPipeHandleState(
            pipe.as_raw_handle(),
            &PIPE_NOWAIT,
            std::ptr::null(),
            std::ptr::null(),
        )
    } == 0
    {
        return Err(io::Error::last_os_error());
    }
    Ok(pipe)
}

#[cfg(unix)]
pub fn connect(name: &str) -> io::Result<Stream> {
    if !local_socket(name) {
        return Err(io::ErrorKind::InvalidInput.into());
    }
    let socket = Stream::connect(name)?;
    socket.set_nonblocking(true)?;
    Ok(socket)
}

pub fn alive(stream: &mut Stream) -> bool {
    // We report the game's own achievements. No memory rules, inbound commands
    // or extra popups. Drain a bounded amount so the launcher can send its list.
    #[cfg(windows)]
    {
        use std::os::windows::io::AsRawHandle;
        use std::ptr::null_mut;
        extern "system" {
            fn PeekNamedPipe(
                pipe: *mut std::ffi::c_void,
                buffer: *mut u8,
                len: u32,
                read: *mut u32,
                available: *mut u32,
                left: *mut u32,
            ) -> i32;
        }
        // File::read can translate both empty and disconnected pipes to Ok(0).
        // SAFETY: only the count of available bytes is requested.
        let mut available = 0;
        if unsafe {
            PeekNamedPipe(
                stream.as_raw_handle(),
                null_mut(),
                0,
                null_mut(),
                &mut available,
                null_mut(),
            )
        } == 0
        {
            return false;
        }
        if available == 0 {
            return true;
        }
    }
    let mut bytes = [0u8; 4096];
    match stream.read(&mut bytes) {
        Ok(n) => n != 0,
        #[cfg(windows)]
        Err(e) if e.raw_os_error() == Some(232) => true, // PIPE_NOWAIT: ERROR_NO_DATA
        Err(e) => matches!(
            e.kind(),
            io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
        ),
    }
}

pub fn advance(out: &mut impl Write, line: &[u8], sent: &mut usize) -> io::Result<bool> {
    match out.write(&line[*sent..]) {
        Ok(0) => return Ok(false), // byte-mode PIPE_NOWAIT with a full buffer
        Ok(n) => *sent += n,
        Err(e)
            if matches!(
                e.kind(),
                io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
            ) => {}
        Err(e) => return Err(e),
    }
    Ok(*sent == line.len())
}
