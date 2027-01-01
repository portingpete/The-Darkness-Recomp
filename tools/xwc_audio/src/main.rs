use std::env;
use std::fs::{File, OpenOptions};
use std::io::{Cursor, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

fn decode_soundtrack(
    path: &Path,
    timeline: &darkrecomp_xwc_audio::xma::HeaderDerivedTimeline,
) -> Result<Vec<u8>, String> {
    if !path.is_file() {
        return Err("Expected a local media file".into());
    }
    let frames = timeline.header_derived_frames_per_channel;
    let stride = u64::from(timeline.channels) * 2;
    if frames == 0 || frames > darkrecomp_xwc_audio::xma::MAX_PCM_BYTES / stride {
        return Err("Outside PCM pack size limits".into());
    }
    // FFmpeg rebases the container clock to zero. Keep any gap between
    // picture start and the first audio packet, then trim on the slot clock.
    // Read one extra frame to distinguish an exact fit from a longer edit.
    let filter = format!(
        "aresample={}:first_pts=0,atrim=end_sample={}",
        timeline.rate,
        frames + 1
    );
    let mut result = Command::new(env::var_os("DARK_FFMPEG").unwrap_or_else(|| "ffmpeg".into()))
        .args([
            "-nostdin",
            "-v",
            "error",
            "-xerror",
            "-protocol_whitelist",
            "file",
            "-i",
        ])
        .arg(path)
        .args(["-map", "0:a:0", "-vn", "-sn", "-dn", "-af", &filter, "-ac"])
        .arg(timeline.channels.to_string())
        .args(["-c:a", "pcm_s16le", "-f", "s16le", "pipe:1"])
        .stderr(Stdio::inherit())
        .output()
        .map_err(|e| format!("Cannot launch FFmpeg. Install it or set DARK_FFMPEG ({e})"))?;
    let size = result.stdout.len() as u64;
    if !result.status.success() || size == 0 || size % stride != 0 {
        return Err("Cannot decode the first audio stream".into());
    }
    match (size / stride).cmp(&frames) {
        std::cmp::Ordering::Less => eprintln!(
            "Padding the end with {} silent frames",
            frames - size / stride
        ),
        std::cmp::Ordering::Greater => eprintln!("Trimming the end to {frames} frames"),
        std::cmp::Ordering::Equal => {}
    }
    result.stdout.resize((frames * stride) as usize, 0);
    Ok(result.stdout)
}

fn run() -> Result<(), String> {
    let mut args = env::args_os().skip(1);
    if let Some(first) = args.next() {
        if first == "append-tv" || first == "pack-tv-voice" {
            let mut xbox = File::open(args.next().ok_or("Missing Xbox TV bank")?)
                .map_err(|e| e.to_string())?;
            let mut ps3 =
                File::open(args.next().ok_or("Missing PS3 TV bank")?).map_err(|e| e.to_string())?;
            let output = PathBuf::from(args.next().ok_or("Missing new output file")?);
            let names = args
                .map(|n| {
                    n.into_string()
                        .map_err(|_| "Invalid TV wave name".to_string())
                })
                .collect::<Result<Vec<_>, _>>()?;
            let create = || {
                OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .open(&output)
                    .map_err(|e| e.to_string())
            };
            let file = if first == "append-tv" {
                darkrecomp_xwc_audio::television::append(&mut xbox, &mut ps3, &names, create)?
            } else {
                let [name] = names.as_slice() else {
                    return Err("Expected one exact new TV wave name".into());
                };
                let scratch = output.with_extension(format!("pcm-{}.tmp", std::process::id()));
                let mut temp = OpenOptions::new()
                    .read(true)
                    .write(true)
                    .create_new(true)
                    .open(&scratch)
                    .map_err(|e| e.to_string())?;
                let result = darkrecomp_xwc_audio::television::voice(
                    &mut xbox, &mut ps3, name, &mut temp, create,
                );
                drop(temp);
                std::fs::remove_file(&scratch).map_err(|e| e.to_string())?;
                result?
            };
            file.sync_all().map_err(|e| e.to_string())?;
            return Ok(());
        }
        if first == "pack-pcm" || first == "pack-media" {
            let input = args.next().ok_or("Missing input XWC")?;
            let name = args
                .next()
                .ok_or("Missing exact wave name")?
                .into_string()
                .map_err(|_| "Wave name must be UTF-8")?;
            let sound = PathBuf::from(args.next().ok_or("Missing audio input")?);
            let output = args.next().ok_or("Missing new .drpcm file")?;
            if args.next().is_some() {
                return Err("Too many arguments".into());
            }
            let mut file = File::open(input).map_err(|e| e.to_string())?;
            let bank = darkrecomp_xwc_audio::inspect(&mut file)?;
            let mut matches = bank.waves.iter().filter(|w| w.name == name);
            let wave = matches.next().ok_or("Wave not found")?;
            if matches.next().is_some() {
                return Err("Ambiguous wave name".into());
            }
            let create = || {
                OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .open(output)
                    .map_err(|e| e.to_string())
            };
            let out = if first == "pack-media" {
                let timeline =
                    darkrecomp_xwc_audio::xma::header_derived_timeline(&mut file, &bank, wave)?;
                let mut pcm = Cursor::new(decode_soundtrack(&sound, &timeline)?);
                darkrecomp_xwc_audio::xma::pack_pcm(&mut file, &bank, wave, &mut pcm, create)?
            } else {
                let mut pcm = File::open(sound).map_err(|e| e.to_string())?;
                darkrecomp_xwc_audio::xma::pack_pcm(&mut file, &bank, wave, &mut pcm, create)?
            };
            out.sync_all().map_err(|e| e.to_string())?;
            println!("Packed PCM for {name}");
            return Ok(());
        }
        if first == "validate-xma" {
            let input = args.next().map(PathBuf::from).ok_or("Missing input XWC")?;
            if args.next().is_some() {
                return Err("Too many arguments".into());
            }
            let mut file = File::open(&input).map_err(|e| format!("{}: {e}", input.display()))?;
            let bank = darkrecomp_xwc_audio::inspect(&mut file)?;
            let mut mono = 0usize;
            let mut stereo = 0usize;
            for wave in &bank.waves {
                let xma = darkrecomp_xwc_audio::xma::describe(&mut file, &bank, wave)
                    .map_err(|error| format!("{}: {error}", wave.name))?;
                if xma.channels == 1 {
                    mono += 1;
                } else {
                    stereo += 1;
                }
            }
            println!("{{\"kind\":\"xma-envelope-validation\",\"waves\":{},\"mono\":{},\"stereo\":{},\"audioDecoded\":false}}",bank.waves.len(),mono,stereo);
            return Ok(());
        }
        if first == "raw-timeline" {
            let input = args.next().map(PathBuf::from).ok_or("Missing input XWC")?;
            let name = args
                .next()
                .ok_or("Missing exact wave name")?
                .into_string()
                .map_err(|_| "Wave name must be UTF-8")?;
            if args.next().is_some() {
                return Err("Too many arguments".into());
            }
            let mut file = File::open(&input).map_err(|e| format!("{}: {e}", input.display()))?;
            let bank = darkrecomp_xwc_audio::inspect(&mut file)?;
            let matches = bank
                .waves
                .iter()
                .filter(|w| w.name == name)
                .collect::<Vec<_>>();
            if matches.len() != 1 {
                return Err("Wave name must identify exactly one record".into());
            }
            let timeline =
                darkrecomp_xwc_audio::xma::header_derived_timeline(&mut file, &bank, matches[0])?;
            let header_derived_minus_metadata =
                i128::from(timeline.header_derived_frames_per_channel)
                    - i128::from(timeline.metadata_samples_per_channel);
            println!("{{\"kind\":\"xma-header-derived-timeline\",\"channels\":{},\"rate\":{},\"packets\":{},\"headerDerivedCodecFrames\":{},\"headerDerivedFramesPerChannel\":{},\"metadataSamplesPerChannel\":{},\"headerDerivedMinusMetadataSamplesPerChannel\":{},\"audioDecoded\":false}}",
                timeline.channels, timeline.rate, timeline.packets,
                timeline.header_derived_codec_frames, timeline.header_derived_frames_per_channel,
                timeline.metadata_samples_per_channel, header_derived_minus_metadata);
            return Ok(());
        }
        if first == "export-xma" {
            let input = args.next().map(PathBuf::from).ok_or("Missing input XWC")?;
            let name = args
                .next()
                .ok_or("Missing exact wave name")?
                .into_string()
                .map_err(|_| "Wave name must be UTF-8")?;
            let output = args
                .next()
                .map(PathBuf::from)
                .ok_or("Missing NEW output RIFF path")?;
            if args.next().is_some() {
                return Err("Too many arguments".into());
            }
            let mut file = File::open(&input).map_err(|e| format!("{}: {e}", input.display()))?;
            let bank = darkrecomp_xwc_audio::inspect(&mut file)?;
            let matches = bank
                .waves
                .iter()
                .filter(|w| w.name == name)
                .collect::<Vec<_>>();
            if matches.len() != 1 {
                return Err("Wave name must identify exactly one record".into());
            }
            let xma = darkrecomp_xwc_audio::xma::describe(&mut file, &bank, matches[0])?;
            let mut out = OpenOptions::new()
                .write(true)
                .create_new(true)
                .open(&output)
                .map_err(|e| e.to_string())?;
            xma.export(&mut file, &mut out)?;
            out.sync_all().map_err(|e| e.to_string())?;
            println!("XMA2 RIFF exported: channels={} rate={} metadata_samples={} encoded_bytes={} (audio not decoded; delay/trimming not certified)",xma.channels,xma.rate,xma.samples,xma.data_bytes);
            return Ok(());
        }
        args = env::args_os().skip(1);
    }
    let input = args
        .next()
        .map(PathBuf::from)
        .ok_or("Usage: darkrecomp-xwc-audio INPUT.xwc [NEW_REPORT.json]\n  validate-xma INPUT.xwc\n  export-xma INPUT.xwc EXACT_WAVE_NAME NEW_OUTPUT.xma.wav\n  raw-timeline INPUT.xwc EXACT_WAVE_NAME\n  pack-pcm INPUT.xwc EXACT_WAVE_NAME INPUT.s16le NEW.drpcm\n  pack-media INPUT.xwc EXACT_WAVE_NAME LOCAL_MEDIA NEW.drpcm")?;
    let output = args.next().map(PathBuf::from);
    if args.next().is_some() {
        return Err("Too many arguments".into());
    }
    let mut file = File::open(&input).map_err(|e| format!("{}: {e}", input.display()))?;
    let bank = darkrecomp_xwc_audio::inspect(&mut file)?;
    if let Some(output) = output {
        let mut report = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&output)
            .map_err(|e| e.to_string())?;
        report
            .write_all(bank.json().as_bytes())
            .map_err(|e| e.to_string())?;
        println!(
            "sections={} waves={} metadata_only=1",
            bank.sections.len(),
            bank.waves.len()
        );
    } else {
        print!("{}", bank.json());
    }
    Ok(())
}
fn main() {
    if let Err(error) = run() {
        eprintln!("{error}");
        std::process::exit(1);
    }
}
