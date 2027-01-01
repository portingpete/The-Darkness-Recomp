//! Bounded host-side decoding for texture archives and menu patches. No guest calls.
mod menu;

use miniz_oxide::inflate::{
    core::{decompress, inflate_flags, DecompressorOxide},
    TINFLStatus,
};
use std::slice;

const MAX_IMAGES: usize = 65_536;
const FOOTER: usize = 96;
const HEADER: u32 = 48;
const MIP_HEADER: u32 = 28;
const ABSENT: u32 = u32::MAX;

fn expand(source: &[u8], output: &mut [u8]) -> bool {
    let flags = inflate_flags::TINFL_FLAG_PARSE_ZLIB_HEADER
        | inflate_flags::TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF;
    let (status, consumed, produced) =
        decompress(&mut DecompressorOxide::new(), source, output, 0, flags);
    status == TINFLStatus::Done && consumed == source.len() && produced == output.len()
}

fn word(bytes: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_le_bytes(
        bytes.get(at..at.checked_add(4)?)?.try_into().ok()?,
    ))
}

// Indexed by the original image ordinal. The logical directory's own
// streaming offset can describe a different mip. Use only the matching
// physical table record and let the caller compare the full mip headers.
#[repr(C)]
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Mapping {
    pub first: u32,
    pub end: u32,
    pub source: u32,
    pub offset: u32,
    pub limit: u32,
}

fn directory(suffix: &[u8], size: u32) -> Option<Vec<Mapping>> {
    let footer = suffix.get(suffix.len().checked_sub(FOOTER)?..)?;
    let start = word(footer, 80)?;
    let length = word(footer, 84)? as usize;
    let count = word(footer, 88)? as usize;
    if suffix.len() > size as usize
        || count == 0
        || count > MAX_IMAGES
        || count != word(footer, 40)? as usize
        || start as usize + length + FOOTER != size as usize
    {
        return None;
    }
    let begin = suffix.len().checked_sub(length + FOOTER)?;
    let records = suffix.get(begin..begin + length)?;
    let mut output: Vec<Mapping> = Vec::with_capacity(count);
    let mut cursor = 0;
    for _ in 0..count {
        let name = word(records, cursor + 8)? as usize;
        if !(1..=1024).contains(&name) {
            return None;
        }
        let fields = cursor + 12 + ((name + 3) & !3);
        let first = word(records, fields + 36)?;
        cursor = fields + 58;
        if cursor > length
            || !(1..=16).contains(&word(records, fields + 4)?)
            || word(records, fields + 8)? != 0x300
            || first >= start
        {
            return None;
        }
        if let Some(previous) = output.last_mut() {
            if first <= previous.first {
                return None;
            }
            previous.end = first;
        } else if first != HEADER {
            return None;
        }
        output.push(Mapping {
            first,
            end: start,
            source: ABSENT,
            offset: 0,
            limit: 0,
        });
    }
    (cursor == length).then_some(output)
}

fn assign(entries: &mut [Mapping], table: &[u8], size: u32, source: u32) -> Option<()> {
    let count = word(table, 0)? as usize;
    if count == 0
        || count > entries.len()
        || table.len() != 4 + count * 8
        || table.len() > size as usize
    {
        return None;
    }
    let mut offsets = Vec::with_capacity(count);
    for row in table[4..].chunks_exact(8) {
        let id = word(row, 0)? as usize;
        let offset = word(row, 4)?;
        let entry = entries.get_mut(id)?;
        if entry.source != ABSENT || (offset as usize) < table.len() {
            return None;
        }
        entry.source = source;
        entry.offset = offset;
        offsets.push((offset, id));
    }
    // Table order need not follow physical order. No record may borrow
    // length from a neighbor, even when its own payload size looks valid.
    offsets.sort_unstable();
    let mut limit = size;
    for (offset, id) in offsets.into_iter().rev() {
        if offset.checked_add(MIP_HEADER)? > limit {
            return None;
        }
        entries[id].limit = limit;
        limit = offset;
    }
    Some(())
}

/// # Safety
/// The native reader owns separate readable input and writable output buffers
/// for the indicated lengths. It must discard all output on failure.
#[no_mangle]
pub unsafe extern "C" fn dark_xdf_inflate(
    source: *const u8,
    bytes: u32,
    output: *mut u8,
    capacity: u32,
) -> u32 {
    if source.is_null()
        || output.is_null()
        || !(6..=128 << 20).contains(&bytes)
        || !(1..=512 << 20).contains(&capacity)
    {
        return 0;
    }
    let source = unsafe { slice::from_raw_parts(source, bytes as usize) };
    let output = unsafe { slice::from_raw_parts_mut(output, capacity as usize) };
    u32::from(expand(source, output))
}

#[repr(C)]
pub struct Table {
    pub data: *const u8,
    pub bytes: u32,
    pub size: u32,
}

/// # Safety
/// The suffix and two table buffers must be readable. The output must hold
/// capacity aligned, non-overlapping Mapping values. No pointer is retained.
#[no_mangle]
pub unsafe extern "C" fn dark_xtc_map(
    suffix: *const u8,
    bytes: u32,
    nominal: u32,
    tables: *const Table,
    output: *mut Mapping,
    capacity: u32,
) -> u32 {
    if suffix.is_null()
        || output.is_null()
        || tables.is_null()
        || !(96..=128 << 20).contains(&bytes)
        || capacity as usize > MAX_IMAGES
        || capacity == 0
    {
        return 0;
    }
    let suffix = unsafe { slice::from_raw_parts(suffix, bytes as usize) };
    let Some(mut entries) = directory(suffix, nominal) else {
        return 0;
    };
    if entries.len() > capacity as usize {
        return 0;
    }
    let tables = unsafe { slice::from_raw_parts(tables, 2) };
    for (index, input) in tables.iter().enumerate() {
        if input.data.is_null() || !(12..=4 + MAX_IMAGES as u32 * 8).contains(&input.bytes) {
            return 0;
        }
        let data = unsafe { slice::from_raw_parts(input.data, input.bytes as usize) };
        if assign(&mut entries, data, input.size, index as u32).is_none() {
            return 0;
        }
    }
    unsafe { std::ptr::copy_nonoverlapping(entries.as_ptr(), output, entries.len()) };
    entries.len() as u32
}

#[cfg(test)]
mod tests;
