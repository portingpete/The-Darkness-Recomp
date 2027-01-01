//! Local TV expansion. Keep existing indices and file offsets stable. The
//! Xbox voice supplies timing and spatialisation. The pack supplies the
//! soundtrack for the new, separately identified wave.
use crate::{inspect, metadata, read_at, word, xma, Bank, Result, Wave, ENTRY};
use std::collections::BTreeSet;
use std::io::{Read, Seek, SeekFrom, Write};

mod timing;
use timing::Carrier;

const TABLES: [&str; 9] = [
    "WAVEDIRECTORY2",
    "WAVEDATA",
    "STRINGS",
    "WAVEIDS",
    "WAVEDATA2",
    "WAVEMATERIALS",
    "NORMALPARAMS",
    "MATERIALPARAMS",
    "SFXDESC2",
];
const BLOCK: u64 = 2048;
const RATE: u32 = 44100;
const XBOX_COUNT: usize = 52;
const PS3_COUNT: usize = 72;
const MPEG_FRAME: u32 = 1152;

fn tv_bank<R: Read + Seek>(reader: &mut R) -> Result<Bank> {
    let bank = inspect(reader)?;
    if !(1..=128).contains(&bank.waves.len())
        || !bank.sections.iter().map(|s| s.name.as_str()).eq(TABLES)
    {
        return Err("Expected the original Streamed_TV bank".into());
    }
    let mut cursor = 48;
    let count = bank.waves.len() as u64;
    for (s, width) in bank.sections.iter().zip([0, 0, 0, 2, 24, 0, 8, 0, 20]) {
        if s.data_offset() != cursor || s.words[0] != 0 || s.words[1] != 0 || s.words[7] != 0 {
            return Err(format!("Unexpected TV bank section layout in {}", s.name));
        }
        let expected = match s.name.as_str() {
            "STRINGS" => (s.byte_count(), s.byte_count()),
            "WAVEDATA" => (s.byte_count(), count),
            _ if width == 0 => (0, 0),
            _ => (width * count, count),
        };
        if (s.byte_count(), u64::from(s.count())) != expected {
            return Err(format!("Unexpected TV bank record count in {}", s.name));
        }
        cursor += s.byte_count();
    }
    let ids = metadata(reader, &bank.sections[3])?;
    let params = metadata(reader, &bank.sections[6])?;
    let effects = metadata(reader, &bank.sections[8])?;
    let mut names = BTreeSet::new();
    let mut end = BLOCK;
    for (i, w) in bank.waves.iter().enumerate() {
        if !w.name.starts_with("video_")
            || !names.insert(w.name.to_ascii_lowercase())
            || !w.name.is_ascii()
            || w.name.len() > 128
            || w.words[5] != 0
            || u64::from(w.words[3]) != end
            || w.words[4] < 4096
            || w.words[4] % 2048 != 0
            || ids[2 * i..2 * i + 2] != (i as u16).to_le_bytes()
            || word(&params, 8 * i) != i as u32
            || word(&params, 8 * i + 4) != 1
            || word(&effects, 20 * i) != w.words[2]
            || word(&effects, 20 * i + 4) != 1
            || word(&effects, 20 * i + 16) != i as u32
        {
            return Err(format!("Unexpected TV sound record {i}"));
        }
        end += u64::from(w.words[4]);
    }
    if end != bank.sections[2].data_offset() || cursor != bank.directory_offset {
        return Err("TV wave ranges do not match the bank layout".into());
    }
    Ok(bank)
}

fn exact<'a>(bank: &'a Bank, name: &str) -> Result<&'a Wave> {
    bank.waves
        .iter()
        .find(|w| w.name == name)
        .ok_or_else(|| format!("Missing TV wave {name}"))
}

fn carrier<'a>(bank: &'a Bank, source: &Wave, frames: u32) -> Result<(usize, &'a Wave)> {
    bank.waves
        .iter()
        .take(XBOX_COUNT)
        .enumerate()
        .filter(|(_, w)| w.words[1] == source.words[1] && (w.words[0] & 0x7fff_ffff) >= frames)
        .min_by_key(|(_, w)| w.words[0] & 0x7fff_ffff)
        .ok_or_else(|| format!("No complete Xbox TV timeline for {}", source.name))
}

#[derive(Debug)]
struct Mp3Info {
    samples: u32,
    encoded: u32,
    bytes: u32,
    skip: u32,
    max_frame: u32,
}

fn mp3_info<R: Read + Seek>(input: &mut R, w: &Wave) -> Result<Mp3Info> {
    let h = read_at(input, u64::from(w.words[3]), 56)?;
    let half = |i: usize| u32::from(u16::from_le_bytes([h[i], h[i + 1]]));
    let samples = word(&h, 32);
    let encoded = word(&h, 40);
    let bytes = word(&h, 44);
    let skip = half(48);
    let max_frame = half(52);
    let extent = u64::from(bytes) + BLOCK;
    // The audio wrapper describes both the playable samples and the padded
    // MPEG timeline. Its byte count excludes the final bank alignment gap.
    if h[..8] != [0, 3, 0, 0, 0, 0x90, 0, 0]
        || word(&h, 8).checked_add(28) != Some(w.words[4])
        || word(&h, 12) != 1
        || word(&h, 16) != samples
        || &h[28..32] != b"MPEG"
        || samples != w.words[0]
        || !(RATE..=RATE * 10800).contains(&samples)
        || word(&h, 36) != w.words[1]
        || w.words[1] != 0x2b11_0842
        || encoded % MPEG_FRAME != 0
        || !(samples + skip..=samples + 4 * MPEG_FRAME).contains(&encoded)
        || skip != 1681
        || half(50) + 40 != BLOCK as u32
        || !matches!(max_frame, 131 | 314)
        || half(54) != MPEG_FRAME
        || bytes == 0
        || extent.div_ceil(BLOCK) * BLOCK != u64::from(w.words[4])
    {
        return Err(format!("Unsupported PS3 TV audio profile for {}", w.name));
    }
    Ok(Mp3Info {
        samples,
        encoded,
        bytes,
        skip,
        max_frame,
    })
}

fn append_words(data: &mut Vec<u8>, words: &[u32]) {
    for &w in words {
        data.extend(w.to_le_bytes());
    }
}

fn copy_exact<R: Read, W: Write>(reader: &mut R, out: &mut W, bytes: u64) -> Result<()> {
    if std::io::copy(&mut reader.take(bytes), out).map_err(|e| e.to_string())? != bytes {
        return Err("Source ended before its declared extent".into());
    }
    Ok(())
}

/// Construct an expanded bank in a NEW file. The user-provided Xbox stream
/// selected as a carrier always covers the entire local PS3 programme. Appended
/// ranges do not alias stock ranges. All table indices below the stock count,
/// including references in levels that have already been saved, remain stable.
pub fn append<R: Read + Seek, S: Read + Seek, W: Write>(
    xbox: &mut R,
    ps3: &mut S,
    names: &[String],
    create: impl FnOnce() -> Result<W>,
) -> Result<W> {
    let xb = tv_bank(xbox)?;
    let ps = tv_bank(ps3)?;
    if xb.waves.len() != XBOX_COUNT || ps.waves.len() != PS3_COUNT {
        return Err("Expected original Xbox and PS3 TV banks".into());
    }
    if names.is_empty() || names.len() > PS3_COUNT - XBOX_COUNT {
        return Err("Supply 1 to 20 bonus TV programmes".into());
    }
    let mut parts = Vec::new();
    for (i, s) in xb.sections.iter().enumerate() {
        parts.push(if i == 1 { vec![] } else { metadata(xbox, s)? });
    }
    let mut seen: BTreeSet<_> = xb
        .waves
        .iter()
        .map(|w| w.name.to_ascii_lowercase())
        .collect();
    let mut output_offset = xb.sections[2].data_offset();
    let mut sources = Vec::new();
    for (n, name) in names.iter().enumerate() {
        if !seen.insert(name.to_ascii_lowercase())
            || !name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_')
        {
            return Err(format!("Duplicate or invalid bonus programme: {name}"));
        }
        let wave = exact(&ps, name)?;
        let frames = mp3_info(ps3, wave)?.samples;
        let (i, source) = carrier(&xb, wave, frames)?;
        let clock = Carrier::read(xbox, &xb, source, frames)?;
        let index = (xb.waves.len() + n) as u32;
        let string = parts[2].len() as u32;
        parts[2].extend(name.as_bytes());
        parts[2].push(0);
        parts[3].extend((index as u16).to_le_bytes());
        let data_size = clock.size();
        append_words(
            &mut parts[4],
            &[
                frames | 0x8000_0000,
                source.words[1],
                string,
                output_offset as u32,
                data_size,
                0,
            ],
        );
        append_words(&mut parts[6], &[index, 1]);
        let settings = [word(&parts[8], 20 * i + 8), word(&parts[8], 20 * i + 12)];
        append_words(&mut parts[8], &[string, 1, settings[0], settings[1], index]);
        sources.push(clock);
        output_offset += u64::from(data_size);
        if output_offset > 0x7fff_0000 {
            return Err("Expanded TV bank exceeds the guest range".into());
        }
    }
    let total = (xb.waves.len() + names.len()) as u32;
    let metadata_bytes: usize = parts.iter().map(Vec::len).sum();
    let directory = output_offset + metadata_bytes as u64;
    if directory + ENTRY * TABLES.len() as u64 > i32::MAX as u64 {
        return Err("TV index exceeds guest range".into());
    }
    let mut header = read_at(xbox, 0, 48)?;
    header[24..32].copy_from_slice(&directory.to_le_bytes());
    let mut out = create()?;
    out.write_all(&header).map_err(|e| e.to_string())?;
    copy_exact(xbox, &mut out, xb.sections[1].byte_count())?;
    for clock in sources {
        out.write_all(&clock.header).map_err(|e| e.to_string())?;
        xbox.seek(SeekFrom::Start(clock.data_offset))
            .map_err(|e| e.to_string())?;
        copy_exact(xbox, &mut out, u64::from(clock.data_bytes))?;
    }
    let mut table = vec![];
    let mut cursor = 48;
    for (i, part) in parts.iter().enumerate() {
        let mut record = [0u8; 16];
        record[..TABLES[i].len()].copy_from_slice(TABLES[i].as_bytes());
        table.extend(record);
        let next = if i + 1 < TABLES.len() {
            (directory + (i + 1) as u64 * ENTRY) as u32
        } else {
            0
        };
        let size = if i == 1 {
            output_offset as u32 - 48
        } else {
            part.len() as u32
        };
        let count = match i {
            0 | 5 | 7 => 0,
            2 => size,
            _ => total,
        };
        append_words(&mut table, &[0, 0, next, 0, cursor, size, count, 0]);
        cursor += size;
        out.write_all(part).map_err(|e| e.to_string())?;
    }
    out.write_all(&table).map_err(|e| e.to_string())?;
    out.flush().map_err(|e| e.to_string())?;
    Ok(out)
}

/// Copy only complete elementary audio frames, never the header of the next
/// wave. Both versions of the TV bank align each stream to 2048 bytes.
fn mp3_frames<R: Read + Seek, W: Write>(
    input: &mut R,
    w: &Wave,
    info: &Mp3Info,
    out: W,
) -> Result<()> {
    input
        .seek(SeekFrom::Start(u64::from(w.words[3]) + BLOCK))
        .map_err(|e| e.to_string())?;
    let mut remaining = u64::from(info.bytes);
    let mut input = std::io::BufReader::new(input.take(remaining));
    let mut out = std::io::BufWriter::new(out);
    let mut decoded = 0u64;
    let mut frame = [0u8; 512];
    while remaining >= 4 {
        input
            .read_exact(&mut frame[..4])
            .map_err(|e| e.to_string())?;
        let rate = match frame[2] >> 4 {
            2 => 40000,
            7 => 96000,
            _ => return Err("Unexpected TV MP3 bit rate".into()),
        };
        let size = 144 * rate / RATE + u32::from((frame[2] >> 1) & 1);
        if frame[0] != 0xff
            || frame[1] & 0xfe != 0xfa
            || frame[2] & 12 != 0
            || frame[3] >> 6 != 3
            || 144 * rate / RATE + 1 != info.max_frame
            || u64::from(size) > remaining
            || size as usize > frame.len()
        {
            return Err("Truncated or invalid MPEG-1 TV voice".into());
        }
        input
            .read_exact(&mut frame[4..size as usize])
            .map_err(|e| e.to_string())?;
        out.write_all(&frame[..size as usize])
            .map_err(|e| e.to_string())?;
        decoded += u64::from(MPEG_FRAME);
        remaining -= u64::from(size);
    }
    if remaining != 0 || decoded != u64::from(info.encoded) {
        return Err(format!(
            "PS3 TV MPEG extent disagrees with frame count: {} versus {decoded}",
            info.encoded
        ));
    }
    out.flush().map_err(|e| e.to_string())
}

/// Drive FFmpeg from the bounded, local bank stream. A scratch file keeps
/// memory use independent of programme length, even for feature films.
pub fn voice<R: Read + Seek, S: Read + Seek, W: Write>(
    expanded: &mut R,
    ps3: &mut S,
    name: &str,
    pcm: &mut std::fs::File,
    create: impl FnOnce() -> Result<W>,
) -> Result<W> {
    use std::process::{Command, Stdio};
    let xb = tv_bank(expanded)?;
    let ps = tv_bank(ps3)?;
    if !(XBOX_COUNT + 1..=PS3_COUNT).contains(&xb.waves.len()) || ps.waves.len() != PS3_COUNT {
        return Err("Expected expanded Xbox and original PS3 TV banks".into());
    }
    let target = xb.waves[XBOX_COUNT..]
        .iter()
        .find(|w| w.name == name)
        .ok_or("Only an appended TV wave may receive a bonus voice")?;
    let source = exact(&ps, name)?;
    let info = mp3_info(ps3, source)?;
    let samples = info.samples;
    let (_, original) = carrier(&xb, source, samples)?;
    let expected = Carrier::read(expanded, &xb, original, samples)?;
    let start = u64::from(target.words[3]);
    if expected.size() != target.words[4]
        || read_at(expanded, start, expected.header.len())? != expected.header
    {
        return Err("Unexpected appended TV wave header or extent".into());
    }
    // Detect a modified or mixed bank before passing either stream to
    // FFmpeg. The appended wave retains an exact prefix of the packets.
    let mut first = vec![0u8; 65536];
    let mut second = vec![0u8; 65536];
    let mut offset = 0;
    let data_start = start + expected.header.len() as u64;
    while offset < expected.data_bytes {
        let count = (expected.data_bytes - offset).min(first.len() as u32) as usize;
        for (base, buf) in [
            (expected.data_offset, &mut first),
            (data_start, &mut second),
        ] {
            expanded
                .seek(SeekFrom::Start(base + u64::from(offset)))
                .and_then(|_| expanded.read_exact(&mut buf[..count]))
                .map_err(|e| e.to_string())?;
        }
        if first[..count] != second[..count] {
            return Err("Appended TV wave differs from its Xbox carrier".into());
        }
        offset += count as u32;
    }
    let clock = xma::header_derived_timeline(expanded, &xb, target)?;
    let frames = clock.header_derived_frames_per_channel;
    if target.words[0] != samples | 0x8000_0000
        || target.words[1] != source.words[1]
        || clock.rate != RATE
        || clock.channels != 1
        || clock.metadata_samples_per_channel != samples
        || frames != u64::from(expected.encoded_samples)
        || frames < u64::from(samples)
        || frames > xma::MAX_PCM_BYTES / 2
    {
        return Err("Voice and programme timeline do not agree".into());
    }
    if pcm.metadata().map_err(|e| e.to_string())?.len() != 0 {
        return Err("Expected empty private PCM scratch file".into());
    }
    let output = pcm.try_clone().map_err(|e| e.to_string())?;
    let mut child =
        Command::new(std::env::var_os("DARK_FFMPEG").unwrap_or_else(|| "ffmpeg".into()))
            .args([
                "-nostdin",
                "-v",
                "error",
                "-xerror",
                "-f",
                "mp3",
                "-i",
                "pipe:0",
                "-map",
                "0:a:0",
                "-af",
                &format!("atrim=start_sample={}", info.skip),
                "-ar",
                "44100",
                "-ac",
                "1",
                "-c:a",
                "pcm_s16le",
                "-f",
                "s16le",
                "pipe:1",
            ])
            .stdin(Stdio::piped())
            .stdout(output)
            .spawn()
            .map_err(|e| format!("Cannot start FFmpeg: {e}"))?;
    let encoded = mp3_frames(
        ps3,
        source,
        &info,
        child.stdin.take().ok_or("Missing FFmpeg input")?,
    );
    let status = child.wait().map_err(|e| e.to_string())?;
    encoded?;
    let length = pcm.metadata().map_err(|e| e.to_string())?.len();
    if !status.success() || length != u64::from(info.encoded - info.skip) * 2 {
        return Err("Decoded TV audio differs from the declared duration".into());
    }
    pcm.set_len(u64::from(samples) * 2)
        .map_err(|e| e.to_string())?;
    pcm.set_len(frames * 2).map_err(|e| e.to_string())?;
    xma::write_pcm(expanded, &xb, target, pcm, true, create)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    // Synthetic packet boundaries only. No audio bitstream is decoded here.
    fn fixture() -> (Vec<u8>, Wave) {
        let encoded = MPEG_FRAME * 48;
        let samples = encoded - 4560;
        let bytes = 48 * 313u32;
        let size = (2048 + bytes).div_ceil(2048) * 2048;
        let wave = Wave {
            name: "video_test".into(),
            words: [samples, 0x2b11_0842, 0, 0, size, 0],
        };
        let mut data = vec![];
        append_words(
            &mut data,
            &[
                0x300,
                0x9000,
                size - 28,
                1,
                samples,
                0x8000,
                0,
                u32::from_le_bytes(*b"MPEG"),
                samples,
                wave.words[1],
                encoded,
                bytes,
            ],
        );
        for val in [1681u16, 2008, 314, 1152] {
            data.extend(val.to_le_bytes());
        }
        data.resize(2048, 0);
        for _ in 0..48 {
            data.extend([0xff, 0xfb, 0x70, 0xc0]);
            data.resize(data.len() + 309, 0);
        }
        data.resize(size as usize, 0xab);
        (data, wave)
    }

    // Minimal XWC2 banks with synthetic headers. The untouched records
    // exercise the same range and metadata checks as the two full banks.
    fn bank_fixture(ps3: bool) -> Vec<u8> {
        let (body, wave) = if ps3 {
            fixture()
        } else {
            let (data, _, wave) = timing::tests::fixture();
            (data, wave)
        };
        let count = if ps3 { PS3_COUNT } else { XBOX_COUNT };
        let mut parts: [Vec<u8>; 9] = std::array::from_fn(|_| Vec::new());
        parts[1].resize(2048 - 48, 0);
        for i in 0..count {
            let name = parts[2].len() as u32;
            parts[2].extend(format!("video_{i}\0").bytes());
            let offset = 48 + parts[1].len() as u32;
            // Only one Xbox wave is eligible. Both PS3 names use it.
            let eligible = if ps3 { i >= XBOX_COUNT } else { i == 0 };
            let mut fields = wave.words;
            if eligible {
                parts[1].extend_from_slice(&body);
            } else {
                fields[0] = 1;
                fields[4] = 4096;
                parts[1].extend([0; 4096]);
            }
            fields[2] = name;
            fields[3] = offset;
            parts[3].extend((i as u16).to_le_bytes());
            append_words(&mut parts[4], &fields);
            append_words(&mut parts[6], &[i as u32, 1]);
            append_words(&mut parts[8], &[name, 1, 2, 3, i as u32]);
        }
        let directory = 48 + parts.iter().map(Vec::len).sum::<usize>();
        let mut data = b"MOS DATAFILE2.0\0".to_vec();
        data.resize(24, 0);
        data.extend((directory as u64).to_le_bytes());
        data.resize(48, 0);
        let mut table = vec![];
        for (i, part) in parts.into_iter().enumerate() {
            let mut label = [0; 16];
            label[..TABLES[i].len()].copy_from_slice(TABLES[i].as_bytes());
            table.extend(label);
            let next = if i == 8 { 0 } else { directory + (i + 1) * 48 };
            let size = part.len() as u32;
            let records = match i {
                0 | 5 | 7 => 0,
                2 => size,
                _ => count as u32,
            };
            append_words(
                &mut table,
                &[0, 0, next as u32, 0, data.len() as u32, size, records, 0],
            );
            data.extend(part);
        }
        data.extend(table);
        data
    }

    #[test]
    fn appending_two_voices_preserves_the_stock_bank_and_rebases_the_next_wave() {
        let xbox = bank_fixture(false);
        let mut input = Cursor::new(&xbox);
        let original = tv_bank(&mut input).unwrap();
        let first = original.sections[2].data_offset() as usize;
        let names = ["video_53".to_string(), "video_52".to_string()];
        let result = append(
            &mut input,
            &mut Cursor::new(bank_fixture(true)),
            &names,
            || Ok(Vec::new()),
        )
        .unwrap();
        assert_eq!(&result[48..first], &xbox[48..first]);
        let mut expanded = Cursor::new(&result);
        let bank = tv_bank(&mut expanded).unwrap();
        assert_eq!(bank.waves.len(), 54);
        for (a, b) in bank.waves.iter().zip(&original.waves) {
            assert_eq!((&a.name, a.words), (&b.name, b.words));
        }
        let mut offset = first as u32;
        for (name, wave) in names.iter().zip(&bank.waves[XBOX_COUNT..]) {
            assert_eq!(&wave.name, name);
            assert_eq!(wave.words[3], offset);
            // 50,736 playable samples + read-ahead at 3,072 samples per packet.
            assert_eq!(wave.words[4], 2048 + 18 * 2048);
            let clock = xma::header_derived_timeline(&mut expanded, &bank, wave).unwrap();
            assert_eq!(clock.metadata_samples_per_channel, 50_736);
            assert_eq!(clock.header_derived_frames_per_channel, 18 * 3072);
            offset += wave.words[4];
        }
        assert_eq!(bank.sections[2].data_offset(), u64::from(offset));
    }

    #[test]
    fn wrapper_separates_delay_playable_end_and_alignment() {
        let (data, wave) = fixture();
        let mut input = Cursor::new(&data);
        let info = mp3_info(&mut input, &wave).unwrap();
        assert_eq!((info.skip, info.encoded - info.samples), (1681, 4560));
        let mut stream = vec![];
        mp3_frames(&mut input, &wave, &info, &mut stream).unwrap();
        assert_eq!(stream, data[2048..2048 + info.bytes as usize]);
        assert_eq!(input.position(), BLOCK + u64::from(info.bytes));
    }

    #[test]
    fn wrapper_and_frames_must_agree() {
        let (data, wave) = fixture();
        for at in [
            0,
            8,
            12,
            16,
            28,
            32,
            36,
            40,
            44,
            48,
            50,
            52,
            54,
            2048,
            2048 + 313 + 2,
        ] {
            let mut damaged = data.clone();
            damaged[at] ^= 0x10;
            let mut input = Cursor::new(damaged);
            let read = mp3_info(&mut input, &wave)
                .and_then(|info| mp3_frames(&mut input, &wave, &info, std::io::sink()));
            assert!(read.is_err(), "ignored damage at {at}");
        }
        let mut input = Cursor::new(&data[..2048 + 313 * 48 - 1]);
        let info = mp3_info(&mut input, &wave).unwrap();
        assert!(mp3_frames(&mut input, &wave, &info, std::io::sink()).is_err());
    }
}
