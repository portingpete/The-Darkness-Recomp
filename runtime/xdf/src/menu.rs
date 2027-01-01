//! The packager emits little-endian (source offset, length) runs. An offset of
//! u32::MAX inserts the following bytes. Never interpret offsets as file paths.
use super::word;
use std::slice;

fn apply(source: &[u8], mut runs: &[u8], mut target: &mut [u8]) -> Option<()> {
    while !target.is_empty() {
        let offset = word(runs, 0)?;
        let size = word(runs, 4)? as usize;
        if size == 0 || size > target.len() {
            return None;
        }
        runs = &runs[8..];
        let bytes = if offset == u32::MAX {
            let data = runs.get(..size)?;
            runs = &runs[size..];
            data
        } else {
            source.get(offset as usize..)?.get(..size)?
        };
        target[..size].copy_from_slice(bytes);
        target = &mut target[size..];
    }
    runs.is_empty().then_some(())
}

/// # Safety
/// The two inputs must be readable. The output must be writable, initialized
/// and disjoint from both inputs. On failure the caller discards all output.
#[no_mangle]
pub unsafe extern "C" fn dark_menu_patch(
    source: *const u8,
    source_len: u32,
    runs: *const u8,
    runs_len: u32,
    target: *mut u8,
    target_len: u32,
) -> u32 {
    if source.is_null()
        || runs.is_null()
        || target.is_null()
        || !(1..=128 << 20).contains(&source_len)
        || !(8..=1 << 20).contains(&runs_len)
        || !(1..=128 << 20).contains(&target_len)
    {
        return 0;
    }
    let source = unsafe { slice::from_raw_parts(source, source_len as usize) };
    let runs = unsafe { slice::from_raw_parts(runs, runs_len as usize) };
    let target = unsafe { slice::from_raw_parts_mut(target, target_len as usize) };
    u32::from(apply(source, runs, target).is_some())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn copy_and_insert_must_consume_both_buffers_exactly() {
        let mut runs = vec![];
        for (at, size) in [(2u32, 3u32), (u32::MAX, 1), (0, 2)] {
            runs.extend(at.to_le_bytes());
            runs.extend(size.to_le_bytes());
            if at == u32::MAX {
                runs.push(b'!');
            }
        }
        let mut output = [0; 6];
        assert_eq!(apply(b"abcde", &runs, &mut output), Some(()));
        assert_eq!(&output, b"cde!ab");
        for cut in 0..runs.len() {
            assert!(apply(b"abcde", &runs[..cut], &mut output).is_none());
        }
        assert!(apply(b"abcde", &runs, &mut [0; 5]).is_none());
        assert!(apply(b"abcde", &runs, &mut [0; 7]).is_none());
        runs.push(0);
        assert!(apply(b"abcde", &runs, &mut output).is_none());
    }

    #[test]
    fn invalid_runs_cannot_read_past_the_source() {
        for (at, size) in [(0u32, 0u32), (1, 4), (u32::MAX - 1, 1), (0, u32::MAX)] {
            let runs = [at.to_le_bytes(), size.to_le_bytes()].concat();
            assert!(apply(b"abcd", &runs, &mut [0; 4]).is_none());
        }
        assert!(apply(b"", &[255, 255, 255, 255, 4, 0, 0, 0, 1], &mut [0; 4]).is_none());
    }
}
