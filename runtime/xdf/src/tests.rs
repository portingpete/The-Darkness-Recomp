use super::*;

const ZLIB: &[u8] = &[
    120, 156, 51, 48, 52, 50, 54, 49, 53, 51, 183, 176, 52, 24, 101, 141, 178, 204, 135, 58, 11, 0,
    229, 209, 147, 169,
];

fn inflate(source: &[u8], dst: &mut [u8]) -> bool {
    unsafe {
        dark_xdf_inflate(
            source.as_ptr(),
            source.len() as u32,
            dst.as_mut_ptr(),
            dst.len() as u32,
        ) == 1
    }
}

#[test]
fn exact_payload_and_checksum() {
    let mut dst = vec![0; 720];
    assert!(inflate(ZLIB, &mut dst));
    assert_eq!(&dst, &b"0123456789".repeat(72));
    for len in 0..ZLIB.len() {
        assert!(!inflate(&ZLIB[..len], &mut dst));
    }
    assert!(!inflate(&[ZLIB, &[0]].concat(), &mut dst));
    assert!(!inflate(&[ZLIB, ZLIB].concat(), &mut dst));
    assert!(!inflate(ZLIB, &mut [0; 719]));
    assert!(!inflate(ZLIB, &mut [0; 721]));
    let mut wrong = ZLIB.to_vec();
    *wrong.last_mut().unwrap() ^= 1;
    assert!(!inflate(&wrong, &mut dst));
}

fn put(v: &mut [u8], i: usize, n: u32) {
    v[i..i + 4].copy_from_slice(&n.to_le_bytes());
}

fn sample() -> Vec<u8> {
    let mut dir = vec![];
    for (len, offset) in [(1, 48), (4, 120), (7, 256), (9, 512)] {
        let old = dir.len();
        let at = old + 12 + ((len + 3) & !3);
        dir.resize(at + 58, 0);
        put(&mut dir, old + 8, len as u32);
        put(&mut dir, at + 4, 5);
        put(&mut dir, at + 8, 0x300);
        put(&mut dir, at + 36, offset);
    }
    let start = dir.len();
    dir.resize(start + FOOTER, 0);
    put(&mut dir, start + 40, 4);
    put(&mut dir, start + 80, 900);
    put(&mut dir, start + 84, start as u32);
    put(&mut dir, start + 88, 4);
    dir
}
fn table(words: &[u32]) -> Vec<u8> {
    words.iter().flat_map(|x| x.to_le_bytes()).collect()
}

fn map(suffix: &[u8], size: u32, files: [&[u8]; 2], dst: &mut [Mapping]) -> usize {
    let tables = files.map(|b| Table {
        data: b.as_ptr(),
        bytes: b.len() as u32,
        size: 400,
    });
    unsafe {
        dark_xtc_map(
            suffix.as_ptr(),
            suffix.len() as u32,
            size,
            tables.as_ptr(),
            dst.as_mut_ptr(),
            dst.len() as u32,
        ) as usize
    }
}
const SENTINEL: Mapping = Mapping {
    first: 1,
    end: 2,
    source: 3,
    offset: 4,
    limit: 5,
};
#[test]
fn maps_ordinals_without_guessing_omitted_mips() {
    let suffix = sample();
    let nominal = 900 + suffix.len() as u32;
    let mut out = [SENTINEL; 5];
    let a = table(&[2, 2, 100, 0, 20]);
    let b = table(&[1, 3, 12]);
    for s in [&suffix[..], &[&[0; 32], suffix.as_slice()].concat()] {
        assert_eq!(map(s, nominal, [&a, &b], &mut out), 4);
        assert_eq!(
            out,
            [
                Mapping {
                    first: 48,
                    end: 120,
                    source: 0,
                    offset: 20,
                    limit: 100
                },
                Mapping {
                    first: 120,
                    end: 256,
                    source: ABSENT,
                    offset: 0,
                    limit: 0
                },
                Mapping {
                    first: 256,
                    end: 512,
                    source: 0,
                    offset: 100,
                    limit: 400
                },
                Mapping {
                    first: 512,
                    end: 900,
                    source: 1,
                    offset: 12,
                    limit: 400
                },
                SENTINEL
            ]
        );
    }
}

#[test]
fn broken_directory_never_publishes_partial_output() {
    let suffix = sample();
    let nominal = 900 + suffix.len() as u32;
    let mut out = [SENTINEL; 4];
    let a = table(&[2, 2, 100, 0, 20]);
    let b = table(&[1, 3, 12]);
    let end = suffix.len() - FOOTER;
    for offset in 1..suffix.len() {
        assert_eq!(map(&suffix[offset..], nominal, [&a, &b], &mut out), 0);
    }
    for (at, value) in [
        (8, 0),
        (8, 1025),
        (16 + 4, 17),
        (16 + 8, 0x301),
        (16 + 36, 44),
        (74 + 16 + 36, 48),
        (74 + 16 + 36, 900),
        (end + 40, 5),
        (end + 80, 899),
        (end + 84, u32::MAX),
        (end + 88, 0),
        (end + 88, 65537),
    ] {
        let mut bad = suffix.clone();
        put(&mut bad, at, value);
        assert_eq!(map(&bad, nominal, [&a, &b], &mut out), 0, "at {at}");
    }
    assert_eq!(map(&suffix, nominal, [&a, &b], &mut out[..3]), 0);
    assert_eq!(out, [SENTINEL; 4]);
}

#[test]
fn rejects_duplicate_ambiguous_and_truncated_streams() {
    let suffix = sample();
    let nominal = 900 + suffix.len() as u32;
    let mut out = [SENTINEL; 4];
    let b = table(&[1, 3, 12]);
    for words in [
        &[0][..],
        &[1, 1],
        &[2, 2, 100, 2, 20],
        &[2, 2, 100, 0, 100],
        &[1, 1, 11],
        &[1, 4, 24],
        &[1, 3, 90],
        &[1, 1, 373],
        &[1, 1, u32::MAX],
        &[2, 1, 20, 2, 47],
        &[1, 1, 12, 0],
        &[65537, 0, 12],
    ] {
        assert_eq!(map(&suffix, nominal, [&table(words), &b], &mut out), 0);
        assert_eq!(out, [SENTINEL; 4]);
    }
}

#[test]
fn invalid_ffi_arguments_do_not_reach_buffers() {
    use std::ptr::{null, null_mut};
    unsafe {
        assert_eq!(dark_xdf_inflate(null(), 6, null_mut(), 1), 0);
        assert_eq!(dark_xtc_map(null(), 100, 1000, null(), null_mut(), 64), 0);
    }
}
