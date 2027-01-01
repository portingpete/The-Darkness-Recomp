use super::Result;
use std::io::Read;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct Sequence {
    pub width: u32,
    pub height: u32,
    pub fps: (u32, u32),
    aspect_code: u8,
}

#[derive(Debug, PartialEq, Eq)]
pub(super) struct Timeline {
    pub sequence: Sequence,
    pub frames: u64,
}

impl Timeline {
    pub fn duration(&self) -> f64 {
        self.frames as f64 * f64::from(self.sequence.fps.1) / f64::from(self.sequence.fps.0)
    }
}

pub(super) fn reduce(mut n: u64, mut d: u64) -> (u64, u64) {
    let original = (n, d);
    while d != 0 {
        (n, d) = (d, n % d);
    }
    (original.0 / n, original.1 / n)
}

fn sequence(header: [u8; 4], extension: &[u8]) -> Result<Sequence> {
    let base_rate = match header[3] & 15 {
        1 => (24_000, 1001),
        2 => (24, 1),
        3 => (25, 1),
        4 => (30_000, 1001),
        5 => (30, 1),
        6 => (50, 1),
        7 => (60_000, 1001),
        8 => (60, 1),
        _ => return Err("unsupported MPEG-2 frame rate code".into()),
    };
    let width = (u32::from(extension[1] & 1) << 13)
        | (u32::from(extension[2] & 128) << 5)
        | (u32::from(header[0]) << 4)
        | u32::from(header[1] >> 4);
    let height = (u32::from(extension[2] & 96) << 7)
        | (u32::from(header[1] & 15) << 8)
        | u32::from(header[2]);
    let aspect_code = header[3] >> 4;
    if width == 0 || height == 0 || !matches!(aspect_code, 1..=4) || extension[3] & 1 == 0 {
        return Err("invalid MPEG-2 sequence geometry or marker".into());
    }
    let (n, d) = reduce(
        base_rate.0 * u64::from(((extension[5] >> 5) & 3) + 1),
        base_rate.1 * u64::from((extension[5] & 31) + 1),
    );
    Ok(Sequence {
        width,
        height,
        fps: (n as u32, d as u32),
        aspect_code,
    })
}

#[derive(Default)]
struct Scan {
    sequence_header: Option<[u8; 4]>,
    sequence: Option<Sequence>,
    picture: Option<Picture>,
    frames: u64,
    ended: bool,
}

#[derive(Default)]
struct Picture {
    frame_coding: bool,
    has_slice: bool,
}

impl Scan {
    fn finish_picture(&mut self) -> Result<()> {
        if let Some(picture) = self.picture.take() {
            if !picture.frame_coding || !picture.has_slice {
                return Err("incomplete MPEG-2 picture".into());
            }
            self.frames += 1;
        }
        Ok(())
    }

    fn packet(&mut self, code: u8, head: &[u8], len: u64) -> Result<()> {
        if self.ended || (self.sequence.is_none() && self.sequence_header.is_none() && code != 0xb3)
        {
            return Err("expected one MPEG-2 video elementary stream".into());
        }
        if self.sequence_header.is_some()
            && (code != 0xb5 || !head.first().is_some_and(|b| b >> 4 == 1))
        {
            return Err("missing MPEG-2 sequence extension".into());
        }
        match code {
            0xb3 if head.len() >= 8 => {
                self.finish_picture()?;
                self.sequence_header = Some(head[..4].try_into()?);
            }
            0xb5 if head.len() >= 6 && head[0] >> 4 == 1 => {
                let header = self
                    .sequence_header
                    .take()
                    .ok_or("unexpected MPEG-2 sequence extension")?;
                let config = sequence(header, head)?;
                if self.sequence.is_some_and(|old| old != config) {
                    return Err("MPEG-2 changes geometry, aspect or frame rate".into());
                }
                self.sequence = Some(config);
            }
            0xb5 if head.len() >= 5 && head[0] >> 4 == 8 => {
                let picture = self
                    .picture
                    .as_mut()
                    .ok_or("unexpected MPEG-2 picture extension")?;
                if head[2] & 3 != 3 || head[3] & 2 != 0 {
                    return Err("MPEG-2 field pictures and repeated fields are unsupported".into());
                }
                if picture.frame_coding || picture.has_slice {
                    return Err("unexpected MPEG-2 picture extension".into());
                }
                picture.frame_coding = true;
            }
            0xb5 if !head.is_empty() && matches!(head[0] >> 4, 2 | 3 | 4 | 7) => (),
            0xb2 => (),
            0xb8 if head.len() >= 4 => self.finish_picture()?,
            0x00 if head.len() >= 4 => {
                self.finish_picture()?;
                self.picture = Some(Picture::default());
            }
            0x01..=0xaf if !head.is_empty() => {
                let picture = self
                    .picture
                    .as_mut()
                    .ok_or("MPEG-2 slice without a picture")?;
                if !picture.frame_coding {
                    return Err("MPEG-2 slice lacks frame coding".into());
                }
                picture.has_slice = true;
            }
            0xb7 if len == 0 => {
                self.finish_picture()?;
                self.ended = true;
            }
            _ => {
                return Err(
                    format!("unsupported or incomplete MPEG-2 start code 0x{code:02x}").into(),
                )
            }
        }
        Ok(())
    }
}

// Scan start codes across chunks and retain only their short headers. FFmpeg
// checks the coded slices when encoding, and the resulting Ogg must count the
// same number of complete pictures without relying on demuxer duration.
pub(super) fn inspect(mut file: impl Read) -> Result<Timeline> {
    let mut data = [0u8; 32 * 1024];
    let mut previous: Option<(u8, u64)> = None;
    let mut prefix = u32::MAX;
    let mut offset = 0u64;
    let mut head = [0u8; 8];
    let mut scan = Scan::default();
    loop {
        let count = file.read(&mut data)?;
        if count == 0 {
            break;
        }
        for &byte in &data[..count] {
            prefix = (prefix << 8) | u32::from(byte);
            offset += 1;
            if prefix >> 8 == 1 {
                if let Some((code, start)) = previous {
                    let len = (offset - start)
                        .checked_sub(4)
                        .ok_or("overlapping MPEG-2 start codes")?;
                    scan.packet(code, &head[..len.min(head.len() as u64) as usize], len)?;
                } else if offset != 4 {
                    return Err("expected an MPEG-2 sequence header at byte zero".into());
                }
                previous = Some((byte, offset));
            } else if let Some((_, start)) = previous {
                let index = offset - start - 1;
                if index < head.len() as u64 {
                    head[index as usize] = byte;
                }
            }
        }
    }
    if let Some((code, start)) = previous {
        let len = offset - start;
        scan.packet(code, &head[..len.min(head.len() as u64) as usize], len)?;
    }
    if !scan.ended || scan.frames == 0 {
        return Err("incomplete MPEG-2 video (expected pictures and a sequence end)".into());
    }
    Ok(Timeline {
        sequence: scan.sequence.ok_or("missing MPEG-2 sequence")?,
        frames: scan.frames,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packet(code: u8, data: &[u8]) -> Vec<u8> {
        [vec![0, 0, 1, code], data.to_vec()].concat()
    }

    fn stream(rate: u8, end: bool) -> Vec<u8> {
        let mut bytes = packet(
            0xb3,
            &[0x20, 0x01, 0x58, 0x10 | rate, 0xff, 0xff, 0xe0, 0x08],
        );
        bytes.extend(packet(0xb5, &[0x14, 0x8a, 0, 1, 0, 0]));
        for _ in 0..3 {
            bytes.extend(packet(0, &[0, 15, 255, 248]));
            bytes.extend(packet(0xb5, &[0x8f, 0xff, 0xf3, 0x41, 0x80]));
            bytes.extend(packet(1, &[0x11, 0x22]));
        }
        if end {
            bytes.extend(packet(0xb7, &[]));
        }
        bytes
    }

    #[test]
    fn counts_pictures_without_container_timestamps() {
        let result = inspect(stream(4, true).as_slice()).unwrap();
        assert_eq!((result.sequence.width, result.sequence.height), (512, 344));
        assert_eq!(result.sequence.fps, (30_000, 1001));
        assert_eq!(result.frames, 3);
        assert!((result.duration() - 0.1001).abs() < 1e-12);
    }

    #[test]
    fn rejects_malformed_or_incomplete_picture_streams() {
        assert!(inspect(stream(5, false).as_slice()).is_err());
        let mut partial = stream(5, true);
        partial.truncate(partial.len() - 1);
        assert!(inspect(partial.as_slice()).is_err());
        let mut repeated = stream(5, true);
        let coding = repeated
            .windows(8)
            .position(|w| w == [0, 0, 1, 0xb5, 0x8f, 0xff, 0xf3, 0x41])
            .unwrap();
        repeated[coding + 7] |= 2;
        assert!(inspect(repeated.as_slice()).is_err());
        let mut concatenated = stream(5, true);
        concatenated.extend(stream(4, true));
        assert!(inspect(concatenated.as_slice()).is_err());
    }
}
