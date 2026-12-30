//! Make the timing stream just long enough to clock the replacement voice.
//! Guest 827D9C44 subtracts the playable length from the encoded sample count.
//! 827DAD1C uses that difference to size each of three decoder buffers. Merely
//! shortening the playable length can turn hours of unused audio into padding.
use crate::{read_at, word, xma, Bank, Result, Wave};
use std::io::{BufReader, Read, Seek, SeekFrom};

const PACKET: u32 = 2048;
const HEADER: usize = 44;
const FORMAT: usize = 44;

pub(super) struct Carrier {
    pub header: Vec<u8>,
    pub data_offset: u64,
    pub data_bytes: u32,
    pub encoded_samples: u32,
}

impl Carrier {
    pub fn size(&self) -> u32 {
        self.header.len() as u32 + self.data_bytes
    }

    pub fn read<R: Read + Seek>(
        file: &mut R,
        bank: &Bank,
        wave: &Wave,
        samples: u32,
    ) -> Result<Self> {
        let xma = xma::describe(file, bank, wave)?;
        let offset = u64::from(wave.words[3]);
        let header = read_at(file, offset, HEADER)?;
        let packets = xma.data_bytes / PACKET;
        if xma.rate != super::RATE
            || xma.channels != 1
            || xma.format[0] != 4
            || xma.format.len() != FORMAT
            || xma.format[2..12] != [0; 10]
            || !(2..=65536).contains(&packets)
            || word(&header, 16) != xma.samples
            || word(&header, 40) != packets * 4
            || samples == 0
            || samples > xma.samples
        {
            return Err("Unsupported TV voice wrapper".into());
        }
        let seek = read_at(file, offset + HEADER as u64, packets as usize * 4)?;
        file.seek(SeekFrom::Start(xma.data_offset))
            .map_err(|e| e.to_string())?;
        let data = BufReader::with_capacity(65536, file.take(u64::from(xma.data_bytes)));
        plan(header, seek, xma, samples, data)
    }
}

fn big(bytes: &[u8], at: usize) -> u32 {
    u32::from_be_bytes(bytes[at..at + 4].try_into().unwrap())
}

fn plan(
    mut header: Vec<u8>,
    seek: Vec<u8>,
    xma: xma::Xma,
    samples: u32,
    mut data: impl Read,
) -> Result<Carrier> {
    let mut format = xma.format;
    let packets = xma.data_bytes / PACKET;
    let encoded = big(&format, 28);
    if big(&format, 24) != PACKET
        || big(&format, 36) != packets
        || big(&seek, seek.len() - 4) != encoded
        || big(&format, 32) != xma.samples.next_multiple_of(128) + 512
        || !(384..=768).contains(&encoded.saturating_sub(big(&format, 32)))
    {
        return Err("Invalid TV carrier clock or seek table".into());
    }

    // Preserve whole packets and four codec frames of read-ahead, or the
    // original end if closer. Never extend a carrier or rewrite packet data.
    let stop = encoded.min(samples + 4 * 512);
    let mut packet = [0u8; PACKET as usize];
    let mut frames = 0u32;
    let mut kept = 0u32;
    for entry in seek.chunks_exact(4) {
        data.read_exact(&mut packet).map_err(|e| e.to_string())?;
        frames += (big(&packet, 0) >> 26) * 512;
        if packet[3] != 0 || frames != big(entry, 0) || frames > encoded {
            return Err("TV carrier packet does not match its seek table".into());
        }
        kept += 1;
        if kept >= 2 && frames >= stop {
            break;
        }
    }
    if frames < stop || frames - samples > 4 * 512 + 63 * 512 {
        return Err("Unexpected TV carrier padding".into());
    }

    // The original mono 44.1 kHz XMA2 v4 headers store the input sample
    // count in 128-sample units after a 512-sample lead. The encoded count
    // and the big-endian seek entries refer to complete codec frames.
    let input_samples = samples.next_multiple_of(128) + 512;
    format[28..32].copy_from_slice(&frames.to_be_bytes());
    format[32..36].copy_from_slice(&input_samples.to_be_bytes());
    format[36..40].copy_from_slice(&kept.to_be_bytes());
    for at in [16, 32] {
        header[at..at + 4].copy_from_slice(&samples.to_le_bytes());
    }
    let seek_bytes = 4 * kept;
    header[40..44].copy_from_slice(&seek_bytes.to_le_bytes());
    header.extend_from_slice(&seek[..seek_bytes as usize]);
    header.extend_from_slice(&(FORMAT as u32).to_le_bytes());
    header.extend_from_slice(&format);
    let data_bytes = kept * PACKET;
    header.extend_from_slice(&data_bytes.to_le_bytes());
    header.resize(header.len().next_multiple_of(PACKET as usize), 0);
    let size = header.len() as u32 + data_bytes;
    header[8..12].copy_from_slice(&(size - 28).to_le_bytes());
    Ok(Carrier {
        header,
        data_offset: xma.data_offset,
        data_bytes,
        encoded_samples: frames,
    })
}

#[cfg(test)]
pub(super) mod tests {
    use super::*;
    use crate::Section;
    use std::io::Cursor;

    // Each synthetic packet announces six frames. The source seek table
    // crosses an alignment boundary, the shorter programme's table does not.
    const COUNT: u32 = 500;
    const END: u32 = COUNT * 6 * 512;
    const PLAY: u32 = END - 1024;
    const FMT: usize = 48 + 4 * COUNT as usize;
    const PAYLOAD: usize = 4096;

    pub(in crate::television) fn fixture() -> (Vec<u8>, Bank, Wave) {
        let size = PAYLOAD as u32 + COUNT * PACKET;
        let mut bytes = vec![0; size as usize];
        bytes[..8].copy_from_slice(&[0, 3, 0, 0, 0, 0x90, 0, 0]);
        let packed = (44100u32 << 14) | (2 << 10) | (1 << 6) | 2;
        for (at, n) in [
            (8, size - 28),
            (12, 1),
            (16, PLAY),
            (32, PLAY),
            (36, packed),
            (40, COUNT * 4),
            (FMT - 4, 44),
            (FMT + 44, COUNT * PACKET),
        ] {
            bytes[at..at + 4].copy_from_slice(&n.to_le_bytes());
        }
        bytes[28..32].copy_from_slice(b"XMA\0");
        bytes[FMT] = 4;
        bytes[FMT + 1] = 1;
        bytes[FMT + 40] = 1;
        for (at, n) in [
            (12, 44100u32),
            (24, PACKET),
            (28, END),
            (32, PLAY + 512),
            (36, COUNT),
        ] {
            bytes[FMT + at..FMT + at + 4].copy_from_slice(&n.to_be_bytes());
        }
        for i in 0..COUNT {
            let at = HEADER + 4 * i as usize;
            bytes[at..at + 4].copy_from_slice(&((i + 1) * 6 * 512).to_be_bytes());
            bytes[PAYLOAD + i as usize * PACKET as usize] = 6 << 2;
        }
        let bank = Bank {
            file_bytes: u64::from(size),
            directory_offset: u64::from(size),
            sections: vec![Section {
                name: "WAVEDATA".into(),
                directory_position: 0,
                words: [0, 0, 0, 0, 0, size, 1, 0],
            }],
            waves: vec![],
        };
        let wave = Wave {
            name: "synthetic".into(),
            words: [PLAY | 0x8000_0000, packed, 0, 0, size, 0],
        };
        (bytes, bank, wave)
    }

    #[test]
    fn bounds_the_guest_padding_and_preserves_complete_packets() {
        let (bytes, mut bank, mut wave) = fixture();
        let samples = 44444;
        let c = Carrier::read(&mut Cursor::new(&bytes), &bank, &wave, samples).unwrap();
        assert_eq!(c.data_offset, PAYLOAD as u64);
        assert_eq!((c.header.len(), c.data_bytes), (2048, 16 * PACKET));
        assert_eq!(word(&c.header, 8), c.size() - 28);
        assert_eq!(word(&c.header, 16), samples);
        assert_eq!(word(&c.header, 40), 16 * 4);
        assert_eq!(&c.header[44..44 + 64], &bytes[44..44 + 64]);
        assert_eq!(c.encoded_samples, 16 * 6 * 512);
        let cut = c.size();
        wave.words[0] = samples | 0x8000_0000;
        wave.words[4] = cut;
        bank.sections[0].words[5] = cut;
        bank.file_bytes = u64::from(cut);
        bank.directory_offset = u64::from(cut);
        let mut result = c.header;
        result.extend_from_slice(&bytes[PAYLOAD..PAYLOAD + c.data_bytes as usize]);
        let mut r = Cursor::new(result);
        let desc = xma::describe(&mut r, &bank, &wave).unwrap();
        assert_eq!(desc.samples, samples);
        assert_eq!(big(&desc.format, 28), c.encoded_samples);
        assert_eq!(big(&desc.format, 32), 45056);
        assert_eq!(big(&desc.format, 36), 16);
        let clock = xma::header_derived_timeline(&mut r, &bank, &wave).unwrap();
        assert_eq!(
            clock.header_derived_frames_per_channel,
            u64::from(c.encoded_samples)
        );
    }

    #[test]
    fn retains_the_original_end_when_the_programme_just_fits() {
        let (bytes, bank, wave) = fixture();
        let c = Carrier::read(&mut Cursor::new(&bytes), &bank, &wave, PLAY).unwrap();
        assert_eq!(c.header, &bytes[..PAYLOAD]);
        assert_eq!(c.size(), wave.words[4]);
        assert_eq!(c.encoded_samples, END);
    }

    #[test]
    fn rejects_wrong_seek_sample_counts_or_incomplete_carriers() {
        let (mut bytes, bank, wave) = fixture();
        for at in [
            16,
            40,
            47,
            FMT + 3,
            FMT + 27,
            FMT + 31,
            FMT + 35,
            FMT + 39,
            PAYLOAD + 3,
            PAYLOAD + 2048,
        ] {
            bytes[at] ^= 4;
            assert!(
                Carrier::read(&mut Cursor::new(&bytes), &bank, &wave, 44444).is_err(),
                "accepted byte {at}"
            );
            bytes[at] ^= 4;
        }
        for samples in [0, PLAY + 1, u32::MAX] {
            assert!(Carrier::read(&mut Cursor::new(&bytes), &bank, &wave, samples).is_err());
        }
        bytes.truncate(PAYLOAD + 16 * 2048 - 1);
        assert!(Carrier::read(&mut Cursor::new(&bytes), &bank, &wave, 44444).is_err());
    }
}
