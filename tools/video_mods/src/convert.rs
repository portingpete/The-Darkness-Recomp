use super::{
    absolute, container, media, ordinary, probe, publish_new, source, Container, Result,
    MAX_VIDEO_BYTES,
};
use std::{
    ffi::{OsStr, OsString},
    fs::{self, File, OpenOptions},
    io::{BufRead, BufReader, Read, Seek},
    path::Path,
    process::{Command, Stdio},
    time::{SystemTime, UNIX_EPOCH},
};

fn video_filter(original: &media::Video, scale: u32) -> Result<String> {
    media::compatible(original, original, false)?;
    if original.codec != "theora" || !original.audio.is_empty() {
        return Err(
            "choose an original video-only Theora slot (its audio is in a separate game bank)"
                .into(),
        );
    }
    if scale == 0 || scale > 2048 / original.width.max(original.height) {
        return Err(
            "scale must be a positive integer that keeps both axes at or below 2048 pixels".into(),
        );
    }
    let width = original.width * scale;
    let height = original.height * scale;
    let (num, den) = original.fps;
    let (sx, sy) = original.pixel_aspect;
    // Express the source display aspect in the target's pixel coordinates.
    let aspect = format!("(dar*{sy}/{sx})");
    Ok(format!(
        "setpts=PTS-STARTPTS,fps={num}/{den},\
        scale=w='max(2,trunc(min({width},{height}*{aspect})/2)*2)':\
        h='max(2,trunc(min({height},{width}/{aspect})/2)*2)',\
        pad={width}:{height}:(ow-iw)/2:(oh-ih)/2,setsar={sx}/{sy}:max=16777215,format=yuv420p"
    ))
}

pub(super) fn scale_option(args: &[OsString]) -> Result<u32> {
    match args {
        [] => Ok(1),
        [flag, factor] if flag == "--scale" => factor
            .to_str()
            .and_then(|s| s.parse::<u32>().ok())
            .filter(|&n| n > 0)
            .ok_or_else(|| "--scale requires a positive integer".into()),
        _ => Err(super::USAGE.into()),
    }
}

pub(super) fn run(args: &[OsString]) -> Result<()> {
    let scale = scale_option(args.get(3..).ok_or(super::USAGE)?)?;
    let original = absolute(Path::new(&args[0]))?;
    let input = absolute(Path::new(&args[1]))?;
    let output = absolute(Path::new(&args[2]))?;
    encode_slot(&original, &input, &output, scale)?;
    println!(
        "Converted {}. Use create or create-batch to import it.",
        output.display()
    );
    Ok(())
}

pub(super) struct EncodedSlot {
    pub bytes: u64,
    pub stock_probe: String,
    pub authored_probe: String,
}

fn encode(
    program: &OsStr,
    input: &Path,
    filter: &str,
    file: &File,
    keyframes_only: bool,
    mpeg_rate: Option<(u32, u32)>,
) -> Result<()> {
    let mut command = Command::new(program);
    command.args([
        "-nostdin",
        "-hide_banner",
        "-loglevel",
        "error",
        "-xerror",
        "-protocol_whitelist",
        "file",
    ]);
    let rate = mpeg_rate.map(|(n, d)| format!("{n}/{d}"));
    if let Some(rate) = &rate {
        command.args([
            "-filter_threads",
            "1",
            "-threads",
            "1",
            "-err_detect",
            "explode",
            "-abort_on",
            "empty_output",
            "-f",
            "mpegvideo",
            "-r",
            rate,
        ]);
    }
    command.arg("-i").arg(input).args([
        "-map",
        "0:V:0",
        "-an",
        "-sn",
        "-dn",
        "-map_metadata",
        "-1",
        "-map_chapters",
        "-1",
        "-vf",
        filter,
        "-c:v",
        "libtheora",
        "-q:v",
        "8",
    ]);
    if keyframes_only {
        command.args(["-g", "1"]);
    }
    if let Some(rate) = &rate {
        // The extra-TV filter assigns one timestamp per decoded picture on
        // this exact time base. The output check rejects any frame count drift.
        command.args(["-threads", "1", "-r", rate, "-fps_mode", "cfr"]);
    }
    let status = command
        .arg("-fs")
        .arg(MAX_VIDEO_BYTES.to_string())
        .args(["-f", "ogg", "pipe:1"])
        .stdin(Stdio::null())
        .stdout(file.try_clone()?)
        .status()
        .map_err(|e| format!("cannot start ffmpeg (install FFmpeg or set DARK_FFMPEG): {e}"))?;
    if !status.success() {
        return Err(format!("FFmpeg conversion failed ({status})").into());
    }
    Ok(())
}

fn decodes(program: &OsStr, path: &Path, serial: bool) -> Result<bool> {
    let mut command = Command::new(program);
    if serial {
        command.args(["-filter_threads", "1"]);
    }
    command
        .args([
            "-nostdin",
            "-hide_banner",
            "-loglevel",
            "error",
            "-xerror",
            "-abort_on",
            "empty_output",
            "-threads",
            "1",
            "-err_detect",
            "explode",
            "-protocol_whitelist",
            "file",
            "-i",
        ])
        .arg(path)
        .args(["-map", "0:v:0"]);
    if serial {
        command.args(["-threads", "1"]);
    }
    let mut child = command
        .args(["-f", "null", "-"])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::piped())
        .spawn()?;
    // Some decoders log a corrupt packet but still exit successfully.
    // Stop on the first error without buffering the rest of a feature film's log.
    let mut message = Vec::new();
    let stderr = child.stderr.take().unwrap();
    let read = BufReader::new(stderr.take(1024)).read_until(b'\n', &mut message);
    if !matches!(read, Ok(0)) {
        let _ = child.kill();
    }
    let status = child.wait()?;
    let bytes = read?;
    if bytes != 0 {
        eprintln!("{}", String::from_utf8_lossy(&message).trim_end());
    }
    Ok(bytes == 0 && status.success())
}

pub(super) fn verify_import(path: &Path) -> Result<()> {
    let program = std::env::var_os("DARK_FFMPEG").unwrap_or_else(|| "ffmpeg".into());
    if !decodes(&program, path, false)? {
        return Err(
            "Theora replacement failed full decode; re-encode from the source footage".into(),
        );
    }
    Ok(())
}

pub(super) fn check_output(output: &Path) -> Result<&Path> {
    if !output
        .extension()
        .and_then(|v| v.to_str())
        .is_some_and(|v| v.eq_ignore_ascii_case("ogg"))
    {
        return Err("choose a new .ogg output file".into());
    }
    let parent = output.parent().ok_or("output parent missing")?;
    ordinary(parent)?;
    if output.try_exists()? {
        return Err("output already exists".into());
    }
    Ok(parent)
}

pub(super) fn encode_slot(
    original: &Path,
    input: &Path,
    output: &Path,
    scale: u32,
) -> Result<EncodedSlot> {
    let parent = check_output(output)?;
    let original_file = source(original)?;
    container(&original_file, Container::Theora)?;
    let (stock, stock_probe) = probe(original)?;
    let filter = video_filter(&stock, scale)?;
    ordinary(input)?;
    if !fs::metadata(input)?.is_file() {
        return Err("authored input must be a local file".into());
    }

    encode_new(input, output, parent, &filter, None, |staged| {
        let encoded = source(staged)?;
        container(&encoded, Container::Theora)?;
        let (result, authored_probe) = probe(staged)?;
        media::compatible(&stock, &result, false)?;
        if result.width != stock.width * scale || result.height != stock.height * scale {
            return Err("converted dimensions differ from the requested scale".into());
        }
        Ok(EncodedSlot {
            bytes: encoded.metadata()?.len(),
            stock_probe,
            authored_probe,
        })
    })
}

pub(super) fn encode_new<T>(
    input: &Path,
    output: &Path,
    parent: &Path,
    filter: &str,
    mpeg_rate: Option<(u32, u32)>,
    verify: impl FnOnce(&Path) -> Result<T>,
) -> Result<T> {
    let stamp = SystemTime::now().duration_since(UNIX_EPOCH)?.as_nanos();
    let staged = parent.join(format!(
        ".darkrecomp-theora-{}-{stamp}.ogg",
        std::process::id()
    ));
    let mut file = OpenOptions::new()
        .read(true)
        .write(true)
        .create_new(true)
        .open(&staged)?;
    let convert = || -> Result<T> {
        let program = std::env::var_os("DARK_FFMPEG").unwrap_or_else(|| "ffmpeg".into());
        // The long PS3 broadcasts consistently needed the independent-frame
        // retry in retail Theora. Avoid encoding an entire episode twice.
        let extra_tv = mpeg_rate.is_some();
        encode(&program, input, filter, &file, extra_tv, mpeg_rate)?;
        super::theora::make_retail_compatible(&mut file)?;
        if !decodes(&program, &staged, extra_tv)? {
            if extra_tv {
                return Err("independent-frame TV stream failed to decode".into());
            }
            eprintln!(
                "The converted stream failed to decode. Retrying with independent keyframes."
            );
            file.rewind()?;
            file.set_len(0)?;
            encode(&program, input, filter, &file, true, mpeg_rate)?;
            super::theora::make_retail_compatible(&mut file)?;
            if !decodes(&program, &staged, false)? {
                return Err("the keyframe stream also failed to decode".into());
            }
        }
        file.sync_all()?;
        drop(file);
        let value = verify(&staged)?;
        publish_new(&staged, output)?;
        Ok(value)
    };
    let result = convert();
    if result.is_err() {
        if let Err(cleanup) = fs::remove_file(&staged) {
            eprintln!(
                "Could not remove incomplete conversion {}: {cleanup}",
                staged.display()
            );
        }
    }
    result
}
