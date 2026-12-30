use super::{Result, MAX_VIDEO_BYTES};
use std::io::{Read, Seek, SeekFrom, Write};

const fn crc_table() -> [u32; 256] {
    let mut table = [0; 256];
    let mut i = 0;
    while i < 256 {
        let mut crc = (i as u32) << 24;
        let mut bit = 0;
        while bit < 8 {
            crc = (crc << 1) ^ if crc >> 31 != 0 { 0x04c11db7 } else { 0 };
            bit += 1;
        }
        table[i] = crc;
        i += 1;
    }
    table
}

fn checksum(page: &[u8]) -> u32 {
    const TABLE: [u32; 256] = crc_table();
    page.iter().fold(0u32, |crc, &byte| {
        (crc << 8) ^ TABLE[((crc >> 24) as u8 ^ byte) as usize]
    })
}

fn read_page(file: &mut impl Read, page: &mut Vec<u8>) -> Result<usize> {
    page.resize(27, 0);
    file.read_exact(page)?;
    if &page[..5] != b"OggS\0" {
        return Err("invalid Ogg page header".into());
    }
    let header = 27 + usize::from(page[26]);
    page.resize(header, 0);
    file.read_exact(&mut page[27..])?;
    let body: usize = page[27..].iter().map(|&n| usize::from(n)).sum();
    page.resize(header + body, 0);
    file.read_exact(&mut page[header..])?;
    Ok(header)
}

fn identification(page: &[u8], header: usize) -> Result<&[u8]> {
    let packet = &page[header..];
    if page[5] != 2 || page[26] != 1 || packet.len() != 42 || &packet[..7] != b"\x80theora" {
        return Err("expected a Theora identification page".into());
    }
    Ok(packet)
}

// This validator is for the standalone, silent retail stream. Independently
// check packet count and the 3.2.0 zero-based granule at an intact EOS.
pub(super) fn retail_frames(file: &mut (impl Read + Seek)) -> Result<u64> {
    let size = file.seek(SeekFrom::End(0))?;
    if size == 0 || size > MAX_VIDEO_BYTES {
        return Err("Theora file outside pack size limits".into());
    }
    file.rewind()?;
    let mut serial = [0; 4];
    let mut index = 0u32;
    let mut shift = 0;
    let mut packets = 0u64;
    let mut continued = false;
    let mut page = Vec::new();
    while file.stream_position()? < size {
        let header = read_page(file, &mut page)?;
        let flags = page[5];
        if index == 0 {
            let id = identification(&page, header)?;
            if id[7..10] != [3, 2, 0] {
                return Err("expected retail Theora 3.2.0".into());
            }
            shift = ((id[40] & 3) << 3) | (id[41] >> 5);
            serial.copy_from_slice(&page[14..18]);
        }
        if page[14..18] != serial
            || page[18..22] != index.to_le_bytes()
            || (flags & 1 != 0) != continued
            || flags & !7 != 0
            || (index != 0 && flags & 2 != 0)
        {
            return Err("invalid or multiplexed retail Theora stream".into());
        }
        let stored = u32::from_le_bytes(page[22..26].try_into()?);
        page[22..26].fill(0);
        if checksum(&page) != stored {
            return Err("invalid Theora page checksum".into());
        }
        let lacing = &page[27..header];
        packets += lacing.iter().filter(|&&lace| lace < 255).count() as u64;
        continued = lacing.last().map_or(continued, |&lace| lace == 255);
        if flags & 4 != 0 {
            if continued || file.stream_position()? != size || packets <= 3 {
                return Err("incomplete or trailing data at Theora end of stream".into());
            }
            let end = u64::try_from(i64::from_le_bytes(page[6..14].try_into()?))?;
            let frames = (end >> shift) + (end & ((1 << shift) - 1)) + 1;
            if frames != packets - 3 {
                return Err("Theora end granule and picture packet count disagree".into());
            }
            return Ok(frames);
        }
        index += 1;
    }
    Err("incomplete Theora stream".into())
}

// Work only on a private output copy. The guest's identification parser at
// 827D4ED0 rejects 3.2.1 with -22. Theora spec A.2.3 defines the corresponding
// change in Ogg granule positions: 3.2.0 numbers keyframes starting at zero.
pub(super) fn make_retail_compatible(file: &mut (impl Read + Write + Seek)) -> Result<bool> {
    let size = file.seek(SeekFrom::End(0))?;
    if size == 0 || size > MAX_VIDEO_BYTES {
        return Err("Theora file outside pack size limits".into());
    }
    file.rewind()?;
    let mut pos = 0;
    let mut serial = [0; 4];
    let mut keyframe_unit = 0;
    let mut ended = false;
    let mut page = Vec::new();
    while pos < size {
        let header = read_page(file, &mut page)?;
        if pos == 0 {
            let id = identification(&page, header)?;
            let version: [u8; 3] = id[7..10].try_into()?;
            if version <= [3, 2, 0] {
                return Ok(false);
            }
            if version != [3, 2, 1] {
                return Err("unsupported Theora bitstream version".into());
            }
            serial.copy_from_slice(&page[14..18]);
            let shift = ((page[header + 40] & 3) << 3) | (page[header + 41] >> 5);
            keyframe_unit = 1i64 << shift;
        }
        if page[14..18] == serial {
            if ended {
                return Err("unexpected page after Theora end of stream".into());
            }
            let stored = u32::from_le_bytes(page[22..26].try_into()?);
            page[22..26].fill(0);
            if checksum(&page) != stored {
                return Err("invalid Theora page checksum".into());
            }
            let granule = i64::from_le_bytes(page[6..14].try_into()?);
            if pos == 0 {
                page[header + 9] = 0;
            } else if granule > 0 {
                if granule < keyframe_unit {
                    return Err("invalid 3.2.1 keyframe position".into());
                }
                page[6..14].copy_from_slice(&(granule - keyframe_unit).to_le_bytes());
            } else if granule < -1 {
                return Err("invalid negative Theora granule position".into());
            }
            // Header-only pages use zero; pages with no completed packet use -1.
            if pos == 0 || granule > 0 {
                let crc = checksum(&page);
                page[22..26].copy_from_slice(&crc.to_le_bytes());
                file.seek(SeekFrom::Start(pos))?;
                file.write_all(&page)?;
            }
            ended = page[5] & 4 != 0;
        }
        pos += page.len() as u64;
    }
    if !ended {
        return Err("incomplete Theora stream".into());
    }
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    fn page(serial: u32, sequence: u32, flags: u8, granule: i64, payload: &[u8]) -> Vec<u8> {
        let mut bytes = vec![0; 28];
        bytes[..4].copy_from_slice(b"OggS");
        bytes[5] = flags;
        bytes[6..14].copy_from_slice(&granule.to_le_bytes());
        bytes[14..18].copy_from_slice(&serial.to_le_bytes());
        bytes[18..22].copy_from_slice(&sequence.to_le_bytes());
        bytes[26] = 1;
        bytes[27] = u8::try_from(payload.len()).unwrap();
        bytes.extend_from_slice(payload);
        let crc = checksum(&bytes);
        bytes[22..26].copy_from_slice(&crc.to_le_bytes());
        bytes
    }

    fn stream(revision: u8, keyframe_bias: i64) -> Vec<u8> {
        let mut id = [0; 42];
        id[..10].copy_from_slice(b"\x80theora\x03\x02\0");
        id[9] = revision;
        id[41] = 6 << 5; // Six low granule bits count frames since the keyframe.
        [
            page(5, 0, 2, 0, &id),
            page(5, 1, 0, 0, b"\x81theora"),
            page(5, 2, 0, 0, b"\x82theora"),
            page(5, 3, 0, keyframe_bias, b"keyframe"),
            page(8, 0, 2, 17, b"other stream"),
            page(5, 4, 0, -1, &[0x20; 255]),
            page(5, 5, 5, keyframe_bias + (8 << 6) + 3, b"frame tail"),
        ]
        .concat()
    }

    #[test]
    fn converts_keyframe_indices_and_crcs_without_changing_packet_data() {
        let mut file = Cursor::new(stream(1, 64));
        assert!(make_retail_compatible(&mut file).unwrap());
        assert_eq!(file.get_ref(), &stream(0, 0));
        assert!(!make_retail_compatible(&mut file).unwrap());
        assert_eq!(file.into_inner(), stream(0, 0));
    }

    #[test]
    fn validates_retail_picture_packets_and_end_granule_independently() {
        let mut id = [0; 42];
        id[..10].copy_from_slice(b"\x80theora\x03\x02\0");
        id[41] = 6 << 5;
        let prefix = [
            page(5, 0, 2, 0, &id),
            page(5, 1, 0, 0, b"\x81theora"),
            page(5, 2, 0, 0, b"\x82theora"),
            page(5, 3, 0, 0, b"first frame"),
        ].concat();
        let mut good = prefix.clone();
        good.extend(page(5, 4, 4, 1, b"second frame"));
        assert_eq!(retail_frames(&mut Cursor::new(good)).unwrap(), 2);
        let mut wrong = prefix.clone();
        wrong.extend(page(5, 4, 4, 2, b"second frame"));
        assert!(retail_frames(&mut Cursor::new(wrong)).is_err());
        assert!(retail_frames(&mut Cursor::new(prefix)).is_err());
    }

    #[test]
    fn rejects_truncated_or_damaged_modern_streams() {
        let mut damaged = stream(1, 64);
        *damaged.last_mut().unwrap() ^= 1;
        assert!(make_retail_compatible(&mut Cursor::new(&mut damaged)).is_err());
        let mut short = stream(1, 64);
        short.pop();
        assert!(make_retail_compatible(&mut Cursor::new(short)).is_err());
        assert!(make_retail_compatible(&mut Cursor::new(stream(1, 3))).is_err());
    }
}
