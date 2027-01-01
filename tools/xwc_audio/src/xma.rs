//! Darkness version-3 XMA wrapper -> RIFF with the original XMA2 chunk.
//! No sample conversion, delay correction, or guessed codec flags are applied.
//! Layout references: vgmstream src/meta/xwc.c and FFmpeg wav_parse_xma2_tag.
use super::{read_at, required, word, Bank, Result, Wave};
use std::io::{Read, Seek, SeekFrom, Write};

#[derive(Debug)]
pub struct Xma {
    pub channels: u32,
    pub rate: u32,
    pub samples: u32,
    pub data_offset: u64,
    pub data_bytes: u32,
    pub format: Vec<u8>,
}

fn region(start: u64, length: u64, lower: u64, upper: u64) -> Result<()> {
    if start < lower || start.checked_add(length).ok_or("Range overflow")? > upper {
        return Err("Wave data range outside its container".into());
    }
    Ok(())
}

pub fn describe<R: Read + Seek>(reader: &mut R, bank: &Bank, wave: &Wave) -> Result<Xma> {
    let data = required(&bank.sections, "WAVEDATA")?;
    let start = u64::from(wave.words[3]);
    let bytes = u64::from(wave.words[4]);
    region(
        start,
        bytes,
        data.data_offset(),
        data.data_offset() + data.byte_count(),
    )?;
    if bytes < 44 {
        return Err("Short XMA wrapper".into());
    }
    let end = start + bytes;
    let header = read_at(reader, start, 44)?;
    if header[..8] != [0, 3, 0, 0, 0, 0x90, 0, 0] || &header[28..32] != b"XMA\0" {
        return Err("Only Darkness version-3 XMA wrappers are supported".into());
    }
    if u64::from(word(&header, 8)) + 28 != bytes {
        return Err("XMA wrapper size disagrees with wave record".into());
    }
    let channels = word(&header, 12);
    let samples = word(&header, 32);
    let packed = word(&header, 36);
    let rate = packed >> 14;
    if !(1..=2).contains(&channels)
        || channels != (packed >> 6) & 15
        || rate == 0
        || samples == 0
        || samples != wave.words[0] & 0x7fff_ffff
        || packed != wave.words[1]
    {
        return Err("XMA wrapper metadata disagrees with wave record".into());
    }
    let seek_bytes = u64::from(word(&header, 40));
    let size_offset = start + 44 + seek_bytes;
    region(size_offset, 4, start, end)?;
    let format_bytes = word(&read_at(reader, size_offset, 4)?, 0);
    // These two original XMA2 versions have a bounded per-stream structure.
    if !(36..=72).contains(&format_bytes) {
        return Err("Unsupported original XMA2 format size".into());
    }
    let format_offset = size_offset + 4;
    region(format_offset, u64::from(format_bytes) + 4, start, end)?;
    let format = read_at(reader, format_offset, format_bytes as usize)?;
    let channels_offset = match format[0] {
        3 => 32,
        4 => 40,
        _ => return Err("Unsupported XMA2 version".into()),
    };
    let streams = usize::from(format[1]);
    if streams != 1 || format.len() != channels_offset + streams * 4 {
        return Err("Only observed one-stream mono/stereo XMA2 is supported".into());
    }
    let format_rate = u32::from_be_bytes(format[12..16].try_into().unwrap());
    if format_rate != rate || u32::from(format[channels_offset]) != channels {
        return Err("XMA2 format disagrees with wrapper rate/channels".into());
    }
    let length_offset = format_offset + u64::from(format_bytes);
    let data_bytes = word(&read_at(reader, length_offset, 4)?, 0);
    let relative_data = (length_offset + 4 - start + 2047) & !2047;
    let data_offset = start + relative_data;
    if data_bytes == 0 || data_bytes % 2048 != 0 {
        return Err("XMA payload must contain complete 2048-byte packets".into());
    }
    region(data_offset, u64::from(data_bytes), start, end)?;
    Ok(Xma {
        channels,
        rate,
        samples,
        data_offset,
        data_bytes,
        format,
    })
}

/// Packet-header arithmetic over a validated payload; no audio is decoded.
#[derive(Debug, PartialEq, Eq)]
pub struct HeaderDerivedTimeline {
    pub channels: u32,
    pub rate: u32,
    pub packets: u64,
    pub header_derived_codec_frames: u64,
    pub header_derived_frames_per_channel: u64,
    pub metadata_samples_per_channel: u32,
}

/// Restrict this diagnostic to the observed TV profile. Export remains broader.
pub fn header_derived_timeline<R: Read + Seek>(
    reader: &mut R,
    bank: &Bank,
    wave: &Wave,
) -> Result<HeaderDerivedTimeline> {
    let xma = describe(reader, bank, wave)?;
    if xma.format[0] != 4
        || xma.format[1] != 1
        || !(1..=2).contains(&xma.channels)
        || !matches!(xma.rate, 44100 | 48000)
    {
        return Err(
            "Header-derived timeline requires XMA2 version 4, one stream, mono/stereo, 44100 or 48000 Hz"
                .into(),
        );
    }
    reader
        .seek(SeekFrom::Start(xma.data_offset))
        .map_err(|e| e.to_string())?;
    let packets = u64::from(xma.data_bytes / 2048);
    let mut packet = [0u8; 2048];
    let mut header_derived_codec_frames = 0u64;
    for index in 0..packets {
        // Read the entire packet so even a truncated final body is rejected.
        reader
            .read_exact(&mut packet)
            .map_err(|e| format!("Cannot read complete XMA packet {index}: {e}"))?;
        let header = u32::from_be_bytes(packet[..4].try_into().unwrap());
        if header & 0xff != 0 {
            return Err(format!(
                "Header-derived timeline does not support nonzero packet skip at packet {index}"
            ));
        }
        header_derived_codec_frames = header_derived_codec_frames
            .checked_add(u64::from(header >> 26))
            .ok_or("Header-derived codec frame count overflow")?;
    }
    let header_derived_frames_per_channel = header_derived_codec_frames
        .checked_mul(512)
        .ok_or("Header-derived frame count overflow")?;
    Ok(HeaderDerivedTimeline {
        channels: xma.channels,
        rate: xma.rate,
        packets,
        header_derived_codec_frames,
        header_derived_frames_per_channel,
        metadata_samples_per_channel: xma.samples,
    })
}
fn packet_key(packet: &[u8]) -> u64 {
    packet.iter().fold(0xcbf29ce484222325u64, |hash, byte| {
        (hash ^ u64::from(*byte)).wrapping_mul(0x100000001b3)
    })
}

// Several TV programs start with identical silence. Find the shortest
// prefix that distinguishes this wave from the rest of its bank.
fn identifying_packets<R: Read + Seek>(
    file: &mut R,
    bank: &Bank,
    wave: &Wave,
    source: &Xma,
    keys: &[u64],
) -> Result<u32> {
    let mut required = 2;
    let mut packet = [0; 2048];
    for other in bank.waves.iter().filter(|w| w.name != wave.name) {
        let candidate = describe(file, bank, other)?;
        if candidate.rate != source.rate || candidate.channels != source.channels {
            continue;
        }
        file.seek(SeekFrom::Start(candidate.data_offset))
            .map_err(|e| e.to_string())?;
        for (i, key) in keys
            .iter()
            .take(candidate.data_bytes as usize / 2048)
            .enumerate()
        {
            file.read_exact(&mut packet).map_err(|e| e.to_string())?;
            if packet_key(&packet) != *key {
                break;
            }
            required = required.max(i + 2);
            if required > keys.len() {
                return Err("TV stream prefix is ambiguous in the original bank".into());
            }
        }
    }
    Ok(required as u32)
}

// Includes the longest feature films on the original disc. The native
// loader streams them while retaining a separate bounded preload budget.
pub const MAX_PCM_BYTES: u64 = 768 * 1024 * 1024;

/// Write a local replacement with one content key per original packet. All PCM
/// is interleaved signed 16-bit little endian on the original decoder timeline.
/// Keep the original packets out of the pack.
pub fn pack_pcm<R: Read + Seek, P: Read + Seek, W: Write>(
    bank_file: &mut R,
    bank: &Bank,
    wave: &Wave,
    pcm: &mut P,
    create: impl FnOnce() -> Result<W>,
) -> Result<W> {
    write_pcm(bank_file, bank, wave, pcm, false, create)
}

/// A new TV wave may reuse the same encoded envelope as a stock programme.
/// Version 4 requires the matching wave index, offset and size in addition to
/// the content of every packet. Unlocated packets cannot select this track.
pub(crate) fn write_pcm<R: Read + Seek, P: Read + Seek, W: Write>(
    bank_file: &mut R,
    bank: &Bank,
    wave: &Wave,
    pcm: &mut P,
    require_location: bool,
    create: impl FnOnce() -> Result<W>,
) -> Result<W> {
    let source = describe(bank_file, bank, wave)?;
    let info = header_derived_timeline(bank_file, bank, wave)?;
    let frames = info.header_derived_frames_per_channel;
    let bytes = frames * u64::from(source.channels) * 2;
    if frames == 0 || bytes > MAX_PCM_BYTES || !(2..=65536).contains(&info.packets) {
        return Err("Outside PCM pack size limits".into());
    }
    let size = pcm.seek(SeekFrom::End(0)).map_err(|e| e.to_string())?;
    if size != bytes {
        return Err(format!(
            "Expected {bytes} bytes of s16le PCM ({frames} frames, {} Hz, {} channels), got {size}",
            source.rate, source.channels
        ));
    }
    pcm.rewind().map_err(|e| e.to_string())?;
    bank_file
        .seek(SeekFrom::Start(source.data_offset))
        .map_err(|e| e.to_string())?;
    let index = bank
        .waves
        .iter()
        .position(|w| w.name == wave.name && w.words == wave.words)
        .ok_or("Missing source wave in bank")?;
    if index > i32::MAX as usize
        || wave.words[3] > i32::MAX as u32
        || wave.words[4] > i32::MAX as u32
    {
        return Err("Source slice outside the streamed opener range".into());
    }
    let mut header = if require_location {
        b"DRPCM004"
    } else {
        b"DRPCM003"
    }
    .to_vec();
    for value in [
        source.rate,
        source.channels,
        frames as u32,
        info.packets as u32,
        0, // number of packets needed to distinguish this program
        index as u32,
        wave.words[3], // absolute wrapper offset passed to the guest slice constructor
        wave.words[4], // complete wrapper length
    ] {
        header.extend(value.to_le_bytes());
    }
    let mut packet = [0u8; 2048];
    let mut keys = Vec::with_capacity(64);
    let mut cursor = 0u32;
    for _ in 0..info.packets {
        bank_file
            .read_exact(&mut packet)
            .map_err(|e| e.to_string())?;
        let key = packet_key(&packet);
        if keys.len() < 64 {
            keys.push(key);
        }
        header.extend(key.to_le_bytes());
        header.extend(cursor.to_le_bytes());
        cursor += u32::from(packet[0] >> 2) * 512;
    }
    if u64::from(cursor) != frames {
        return Err("Source packet timeline changed while importing".into());
    }
    let required = if require_location {
        2
    } else {
        identifying_packets(bank_file, bank, wave, &source, &keys)?
    };
    header[24..28].copy_from_slice(&required.to_le_bytes());
    // A failed format or length check must leave the destination available for a retry.
    let mut output = create()?;
    output.write_all(&header).map_err(|e| e.to_string())?;
    let copied = std::io::copy(&mut pcm.take(bytes), &mut output).map_err(|e| e.to_string())?;
    if copied != bytes {
        return Err("Short PCM input".into());
    }
    Ok(output)
}

impl Xma {
    pub fn riff_header(&self) -> Result<Vec<u8>> {
        // RIFF/WAVE + XMA2(original codec format) + fact(sample count) + data.
        let riff_bytes = 32u64 + self.format.len() as u64 + u64::from(self.data_bytes);
        let riff_bytes = u32::try_from(riff_bytes).map_err(|_| "RIFF exceeds 32-bit size")?;
        let mut out = Vec::with_capacity(40 + self.format.len());
        out.extend_from_slice(b"RIFF");
        out.extend_from_slice(&riff_bytes.to_le_bytes());
        out.extend_from_slice(b"WAVEXMA2");
        out.extend_from_slice(&(self.format.len() as u32).to_le_bytes());
        out.extend_from_slice(&self.format);
        out.extend_from_slice(b"fact\x04\0\0\0");
        out.extend_from_slice(&self.samples.to_le_bytes());
        out.extend_from_slice(b"data");
        out.extend_from_slice(&self.data_bytes.to_le_bytes());
        Ok(out)
    }

    pub fn export<R: Read + Seek, W: Write>(&self, reader: &mut R, out: &mut W) -> Result<()> {
        out.write_all(&self.riff_header()?)
            .map_err(|e| e.to_string())?;
        reader
            .seek(SeekFrom::Start(self.data_offset))
            .map_err(|e| e.to_string())?;
        let mut remaining = u64::from(self.data_bytes);
        let mut buffer = [0u8; 65536];
        while remaining != 0 {
            let count = remaining.min(buffer.len() as u64) as usize;
            reader
                .read_exact(&mut buffer[..count])
                .map_err(|e| e.to_string())?;
            out.write_all(&buffer[..count]).map_err(|e| e.to_string())?;
            remaining -= count as u64;
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::super::Section;
    use super::*;
    use std::io::Cursor;

    fn fixture() -> (Vec<u8>, Bank, Wave) {
        let start = 48;
        let mut bytes = vec![0u8; start + 4096];
        let h = &mut bytes[start..];
        h[..8].copy_from_slice(&[0, 3, 0, 0, 0, 0x90, 0, 0]);
        let samples = 1000u32;
        let packed = (44100u32 << 14) | (2 << 10) | (1 << 6) | 2;
        for (at, value) in [
            (8, 4096 - 28),
            (12, 1),
            (32, samples),
            (36, packed),
            (40, 0),
            (44, 44),
            (92, 2048),
        ] {
            h[at..at + 4].copy_from_slice(&value.to_le_bytes());
        }
        h[28..32].copy_from_slice(b"XMA\0");
        h[48] = 4;
        h[49] = 1;
        h[60..64].copy_from_slice(&44100u32.to_be_bytes());
        h[88] = 1;
        h[2048..].fill(0x55);
        let bank = Bank {
            file_bytes: bytes.len() as u64,
            directory_offset: bytes.len() as u64,
            sections: vec![Section {
                name: "WAVEDATA".into(),
                directory_position: 0,
                words: [0, 0, 0, 0, 48, 4096, 1, 0],
            }],
            waves: vec![],
        };
        let wave = Wave {
            name: "synthetic".into(),
            words: [samples | 0x8000_0000, packed, 0, 48, 4096, 0],
        };
        (bytes, bank, wave)
    }

    #[test]
    fn exports_original_codec_format_and_exact_packet_bytes() {
        let (bytes, bank, wave) = fixture();
        let mut input = Cursor::new(&bytes);
        let xma = describe(&mut input, &bank, &wave).unwrap();
        let mut out = Vec::new();
        xma.export(&mut input, &mut out).unwrap();
        assert_eq!(&out[12..16], b"XMA2");
        assert_eq!(&out[20..64], &bytes[96..140]);
        assert_eq!(word(&out, 4) as usize + 8, out.len());
        assert_eq!(&out[84..], &bytes[2096..]);
        assert_eq!((xma.channels, xma.rate, xma.samples), (1, 44100, 1000));
    }

    #[test]
    fn rejects_bad_ranges_and_inconsistent_metadata() {
        for (offset, value) in [
            (8, 1),
            (12, 2),
            (32, 2000),
            (40, u32::MAX),
            (44, u32::MAX),
            (92, 2049),
        ] {
            let (mut bytes, bank, wave) = fixture();
            bytes[48 + offset..52 + offset].copy_from_slice(&value.to_le_bytes());
            assert!(
                describe(&mut Cursor::new(bytes), &bank, &wave).is_err(),
                "offset {offset}"
            );
        }
        let (bytes, bank, mut wave) = fixture();
        wave.words[3] = 0;
        assert!(describe(&mut Cursor::new(bytes), &bank, &wave).is_err());
    }

    #[test]
    fn rejects_codec_version_rate_and_channel_changes() {
        for offset in [28usize, 48, 49, 60, 88] {
            let (mut bytes, bank, wave) = fixture();
            bytes[48 + offset] ^= 1;
            assert!(
                describe(&mut Cursor::new(bytes), &bank, &wave).is_err(),
                "offset {offset}"
            );
        }
    }

    #[test]
    fn short_input_cannot_create_plausible_export() {
        let (mut bytes, bank, wave) = fixture();
        bytes.truncate(60);
        assert!(describe(&mut Cursor::new(bytes), &bank, &wave).is_err());
    }

    #[test]
    fn pcm_keys_follow_packet_timeline_and_reject_wrong_lengths() {
        let (bytes, mut bank, wave) = header_derived_fixture(&[2 << 26, 3 << 26], 48000, 2);
        bank.waves.push(Wave {
            name: wave.name.clone(),
            words: wave.words,
        });
        let mut source = Cursor::new(bytes);
        let mut pcm = Cursor::new(vec![0x5a; 5 * 512 * 4]);
        let mut output = Vec::new();
        pack_pcm(&mut source, &bank, &wave, &mut pcm, || Ok(&mut output)).unwrap();
        assert_eq!(&output[0..8], b"DRPCM003");
        assert_eq!(word(&output, 8), 48000);
        assert_eq!(word(&output, 12), 2);
        assert_eq!(word(&output, 16), 2560);
        assert_eq!(word(&output, 20), 2);
        assert_eq!(word(&output, 24), 2);
        assert_eq!(word(&output, 28), 0);
        assert_eq!(word(&output, 32), wave.words[3]);
        assert_eq!(word(&output, 36), wave.words[4]);
        assert_eq!(word(&output, 48), 0);
        assert_eq!(word(&output, 60), 1024);
        assert_eq!(&output[64..], pcm.get_ref());
        for n in [10239, 10241] {
            let mut bad = Cursor::new(vec![0; n]);
            assert!(pack_pcm(
                &mut source,
                &bank,
                &wave,
                &mut bad,
                || -> Result<Vec<u8>> { panic!("opened destination before validating the input") }
            )
            .is_err());
        }
    }

    #[test]
    fn shared_silent_packets_delay_identification_and_duplicates_fail_closed() {
        let (bytes, mut bank, wave) = header_derived_fixture(&[1 << 26; 5], 44100, 2);
        let mut file = Cursor::new(bytes);
        let source = describe(&mut file, &bank, &wave).unwrap();
        bank.waves.push(Wave {
            name: "other".into(),
            words: wave.words,
        });
        let start = source.data_offset as usize;
        let keys: Vec<_> = file.get_ref()[start..]
            .chunks_exact(2048)
            .map(packet_key)
            .collect();
        assert!(identifying_packets(&mut file, &bank, &wave, &source, &keys).is_err());
        file.get_mut()[start + 3 * 2048 + 30] ^= 1;
        assert_eq!(
            identifying_packets(&mut file, &bank, &wave, &source, &keys).unwrap(),
            4
        );
    }

    fn header_derived_fixture(headers: &[u32], rate: u32, channels: u32) -> (Vec<u8>, Bank, Wave) {
        let (mut bytes, mut bank, mut wave) = fixture();
        let wrapper_bytes = (headers.len() as u32 + 1) * 2048;
        bytes.resize(48 + wrapper_bytes as usize, 0xa5);
        bank.file_bytes = bytes.len() as u64;
        bank.directory_offset = bank.file_bytes;
        bank.sections[0].words[5] = wrapper_bytes;
        wave.words[4] = wrapper_bytes;
        wave.words[1] = (rate << 14) | (2 << 10) | (channels << 6) | 2;
        for (offset, value) in [
            (8, wrapper_bytes - 28),
            (12, channels),
            (36, wave.words[1]),
            (92, headers.len() as u32 * 2048),
        ] {
            bytes[48 + offset..52 + offset].copy_from_slice(&value.to_le_bytes());
        }
        bytes[108..112].copy_from_slice(&rate.to_be_bytes());
        bytes[136] = channels as u8;
        for (index, header) in headers.iter().enumerate() {
            let at = 48 + 2048 + index * 2048;
            bytes[at..at + 4].copy_from_slice(&header.to_be_bytes());
        }
        (bytes, bank, wave)
    }

    #[test]
    fn header_derived_timeline_aggregates_big_endian_headers_in_exact_payload() {
        let headers = [1 << 26, (17 << 26) | 0x0034_5600, 63 << 26];
        for (rate, channels) in [(44100, 1), (44100, 2), (48000, 1), (48000, 2)] {
            let (mut bytes, bank, wave) = header_derived_fixture(&headers, rate, channels);
            // Bytes outside the selected payload must never contribute or reject it.
            bytes.extend_from_slice(&[0xff; 2048]);
            let timeline = header_derived_timeline(&mut Cursor::new(bytes), &bank, &wave).unwrap();
            assert_eq!(
                timeline,
                HeaderDerivedTimeline {
                    channels,
                    rate,
                    packets: 3,
                    header_derived_codec_frames: 81,
                    header_derived_frames_per_channel: 41472,
                    metadata_samples_per_channel: 1000,
                }
            );
        }
    }

    #[test]
    fn header_derived_timeline_rejects_nonzero_skip_in_later_packet() {
        for skip in [1, 255] {
            let headers = [3 << 26, (17 << 26) | skip];
            let (bytes, bank, wave) = header_derived_fixture(&headers, 44100, 1);
            let error = header_derived_timeline(&mut Cursor::new(bytes), &bank, &wave).unwrap_err();
            assert!(error.contains("nonzero packet skip at packet 1"));
        }
    }

    #[test]
    fn header_derived_timeline_rejects_truncated_headers_bodies_and_partial_packets() {
        let (bytes, bank, wave) = header_derived_fixture(&[3 << 26, 17 << 26], 44100, 1);
        for length in [48 + 4096 + 1, 48 + 4096 + 3, bytes.len() - 1] {
            let error = header_derived_timeline(&mut Cursor::new(&bytes[..length]), &bank, &wave)
                .unwrap_err();
            assert!(error.contains("Cannot read complete XMA packet 1"));
        }
        let mut partial = bytes;
        partial[140..144].copy_from_slice(&2049u32.to_le_bytes());
        let error = header_derived_timeline(&mut Cursor::new(partial), &bank, &wave).unwrap_err();
        assert!(error.contains("complete 2048-byte packets"));
    }

    #[test]
    fn header_derived_timeline_rejects_unsupported_formats_without_narrowing_export() {
        for rate in [22050, 96000] {
            let (bytes, bank, wave) = header_derived_fixture(&[3 << 26], rate, 1);
            let mut input = Cursor::new(bytes);
            let xma = describe(&mut input, &bank, &wave).unwrap();
            xma.export(&mut input, &mut Vec::new()).unwrap();
            let error = header_derived_timeline(&mut input, &bank, &wave).unwrap_err();
            assert!(error.contains("Header-derived timeline requires"));
        }

        // A valid original version-3 format still exports, but has no timing claim.
        let (mut version3, bank, wave) = header_derived_fixture(&[3 << 26], 44100, 1);
        version3[92..96].copy_from_slice(&36u32.to_le_bytes());
        version3[96] = 3;
        version3[128] = 1;
        version3[132..136].copy_from_slice(&2048u32.to_le_bytes());
        let mut input = Cursor::new(version3);
        let xma = describe(&mut input, &bank, &wave).unwrap();
        xma.export(&mut input, &mut Vec::new()).unwrap();
        let error = header_derived_timeline(&mut input, &bank, &wave).unwrap_err();
        assert!(error.contains("Header-derived timeline requires"));

        for (offset, value) in [(96, 5), (97, 2), (136, 3)] {
            let (mut bytes, bank, wave) = header_derived_fixture(&[3 << 26], 44100, 1);
            bytes[offset] = value;
            assert!(header_derived_timeline(&mut Cursor::new(bytes), &bank, &wave).is_err());
        }
    }
}
