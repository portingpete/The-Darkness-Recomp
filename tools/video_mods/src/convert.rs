use super::{
    absolute, container, media, ordinary, probe, publish_new, source, Container, Result,
    MAX_VIDEO_BYTES,
};
use std::{
    ffi::OsString,
    fs::{self, OpenOptions},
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
    // Account for non-square input pixels before padding to the stock screen shape.
    Ok(format!(
        "setpts=PTS-STARTPTS,fps={num}/{den},\
        scale=w='max(2,trunc(min({width},{height}*dar)/2)*2)':\
        h='max(2,trunc(min({height},{width}/dar)/2)*2)',\
        setsar=1,pad={width}:{height}:(ow-iw)/2:(oh-ih)/2,format=yuv420p"
    ))
}

pub(super) fn run(args: &[OsString]) -> Result<()> {
    let scale = match args {
        [_, _, _] => 1,
        [_, _, _, flag, factor] if flag == "--scale" => factor
            .to_str()
            .and_then(|s| s.parse::<u32>().ok())
            .ok_or("--scale requires a positive integer")?,
        _ => return Err(super::USAGE.into()),
    };
    let original = absolute(Path::new(&args[0]))?;
    let input = absolute(Path::new(&args[1]))?;
    let output = absolute(Path::new(&args[2]))?;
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
    let original_file = source(&original)?;
    container(&original_file, Container::Theora)?;
    let (stock, _) = probe(&original)?;
    let filter = video_filter(&stock, scale)?;
    ordinary(&input)?;
    if !fs::metadata(&input)?.is_file() {
        return Err("authored input must be a local file".into());
    }

    let stamp = SystemTime::now().duration_since(UNIX_EPOCH)?.as_nanos();
    let staged = parent.join(format!(
        ".darkrecomp-theora-{}-{stamp}.ogg",
        std::process::id()
    ));
    let file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(&staged)?;
    let convert = || -> Result<()> {
        let program = std::env::var_os("DARK_FFMPEG").unwrap_or_else(|| "ffmpeg".into());
        let status = Command::new(program)
            .args([
                "-nostdin",
                "-hide_banner",
                "-loglevel",
                "error",
                "-xerror",
                "-protocol_whitelist",
                "file",
                "-i",
            ])
            .arg(&input)
            .args([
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
                &filter,
                "-c:v",
                "libtheora",
                "-q:v",
                "8",
                "-fs",
            ])
            .arg(MAX_VIDEO_BYTES.to_string())
            .args(["-f", "ogg", "pipe:1"])
            .stdin(Stdio::null())
            .stdout(file.try_clone()?)
            .status()
            .map_err(|e| format!("cannot start ffmpeg (install FFmpeg or set DARK_FFMPEG): {e}"))?;
        if !status.success() {
            return Err(format!("FFmpeg conversion failed ({status})").into());
        }
        file.sync_all()?;
        drop(file);
        let encoded = source(&staged)?;
        container(&encoded, Container::Theora)?;
        let (result, _) = probe(&staged)?;
        media::compatible(&stock, &result, false)?;
        if result.width != stock.width * scale || result.height != stock.height * scale {
            return Err("converted dimensions differ from the requested scale".into());
        }
        drop(encoded);
        publish_new(&staged, &output)?;
        Ok(())
    };
    if let Err(error) = convert() {
        if let Err(cleanup) = fs::remove_file(&staged) {
            eprintln!(
                "Could not remove incomplete conversion {}: {cleanup}",
                staged.display()
            );
        }
        return Err(error);
    }
    println!(
        "Converted {}. Use create or create-batch to import it.",
        output.display()
    );
    Ok(())
}
