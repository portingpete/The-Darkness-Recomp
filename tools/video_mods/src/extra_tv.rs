use super::{absolute, convert, media, mpeg, probe_text, source, theora, Result, USAGE};
use std::{ffi::OsString, path::Path};

fn scale_option(args: &[OsString]) -> Result<u32> {
    let scale = convert::scale_option(args)?;
    if !matches!(scale, 1 | 2) {
        return Err("convert-tv-extra --scale must be 1 or 2".into());
    }
    Ok(scale)
}

fn target_sar(input: &media::Video, width: u32, height: u32) -> Result<(u32, u32)> {
    let (sx, sy) = input.pixel_aspect;
    let (n, d) = mpeg::reduce(
        u64::from(input.width) * u64::from(sx) * u64::from(height),
        u64::from(input.height) * u64::from(sy) * u64::from(width),
    );
    if n > 0xff_ffff || d > 0xff_ffff {
        return Err("source display aspect cannot be expressed exactly in a Theora header".into());
    }
    Ok((n as u32, d as u32))
}

fn verify_timeline(expected: &media::Video, result: &media::Video) -> Result<()> {
    media::compatible(expected, result, false)?;
    if (result.width, result.height) != (expected.width, expected.height) {
        return Err("converted TV dimensions differ from the requested template scale".into());
    }
    // ffprobe prints seconds to six decimal places. The packet/terminal granule
    // check independently enforces exact picture count with no frame tolerance.
    if result.start.abs() > 0.000001 || (result.duration - expected.duration).abs() > 0.000001 {
        return Err(format!(
            "converted TV timeline differs: start {:.6}s, duration {:.6}s, expected 0 and {:.6}s",
            result.start, result.duration, expected.duration
        )
        .into());
    }
    Ok(())
}

fn suffix(path: &Path, extension: &str) -> bool {
    path.extension()
        .and_then(|s| s.to_str())
        .is_some_and(|s| s.eq_ignore_ascii_case(extension))
}

pub(super) fn run(args: &[OsString]) -> Result<()> {
    let scale = scale_option(args.get(3..).ok_or(USAGE)?)?;
    let template = absolute(Path::new(&args[0]))?;
    let input = absolute(Path::new(&args[1]))?;
    let output = absolute(Path::new(&args[2]))?;
    if !suffix(&template, "ogg") || !suffix(&input, "m2v") {
        return Err(
            "expected an Xbox .ogg template and a local MPEG-2 elementary .m2v input".into(),
        );
    }
    let parent = convert::check_output(&output)?;
    let mut template_file = source(&template)?;
    theora::retail_frames(&mut template_file)?;
    let stock = media::parse_probe(&probe_text(&template, true)?)?;
    if stock.codec != "theora" || !stock.audio.is_empty() {
        return Err("choose a video-only retail Theora template".into());
    }
    media::compatible(&stock, &stock, false)?;
    let (width, height) = (stock.width * scale, stock.height * scale);
    if width > 2048 || height > 2048 {
        return Err("scaled template exceeds 2048 pixels on an axis".into());
    }

    let input_file = source(&input)?;
    let timeline = mpeg::inspect(&input_file)?;
    let ps3 = media::parse_elementary_video(&probe_text(&input, true)?, timeline.duration())?;
    let (n, d) = timeline.sequence.fps;
    if ps3.codec != "mpeg2video"
        || !ps3.audio.is_empty()
        || (ps3.width, ps3.height) != (timeline.sequence.width, timeline.sequence.height)
        || u64::from(ps3.fps.0) * u64::from(d) != u64::from(ps3.fps.1) * u64::from(n)
    {
        return Err(
            "expected one silent MPEG-2 stream matching its scanned geometry and rate".into(),
        );
    }
    let (sar_n, sar_d) = target_sar(&ps3, width, height)?;
    let filter = format!(
        "settb={d}/{n},setpts=N,scale={width}:{height},setsar={sar_n}/{sar_d}:max=16777215,format=yuv420p"
    );
    let expected = media::Video {
        width,
        height,
        pixel_aspect: (sar_n, sar_d),
        fps: (n, d),
        duration: timeline.duration(),
        start: 0.0,
        ..stock
    };
    convert::encode_new(&input, &output, parent, &filter, Some((n, d)), |staged| {
        let frames = theora::retail_frames(&mut source(staged)?)?;
        if frames != timeline.frames {
            return Err(format!(
                "converted TV length differs: {frames} frames, expected {}",
                timeline.frames
            )
            .into());
        }
        let result = media::parse_probe(&probe_text(staged, true)?)?;
        verify_timeline(&expected, &result)
    })?;
    println!(
        "Converted {}: {} frames, {n}/{d} fps, {:.6}s, {width}x{height}, SAR {sar_n}:{sar_d}, Theora 3.2.0.",
        output.display(), timeline.frames, timeline.duration()
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn video() -> media::Video {
        media::Video {
            codec: "theora".into(),
            pixel_format: "yuv420p".into(),
            width: 512,
            height: 344,
            pixel_aspect: (1, 1),
            fps: (30_000, 1001),
            duration: 1.001,
            start: 0.0,
            audio: vec![],
        }
    }

    #[test]
    fn preserves_source_display_aspect_at_both_scales() {
        let mut source = video();
        assert_eq!(target_sar(&source, 200, 152).unwrap(), (1216, 1075));
        assert_eq!(target_sar(&source, 400, 304).unwrap(), (1216, 1075));
        source.pixel_aspect = (129, 128);
        assert_eq!(target_sar(&source, 200, 152).unwrap(), (57, 50));
    }

    #[test]
    fn requires_exact_length_and_zero_start() {
        let expected = video();
        let mut result = expected.clone();
        result.duration += 1.0 / 30.0;
        assert!(verify_timeline(&expected, &result).is_err());
        result.duration = expected.duration;
        result.start = 0.001;
        assert!(verify_timeline(&expected, &result).is_err());
        result.start = 0.0;
        assert!(verify_timeline(&expected, &result).is_ok());
    }

    #[test]
    fn extra_scale_is_at_most_double() {
        assert_eq!(scale_option(&[]).unwrap(), 1);
        assert_eq!(scale_option(&["--scale".into(), "2".into()]).unwrap(), 2);
        assert!(scale_option(&["--scale".into(), "3".into()]).is_err());
    }

    #[test]
    #[ignore = "requires installed FFmpeg and ffprobe"]
    fn round_trip_synthetic_mpeg2_with_ffmpeg() {
        use std::{
            fs,
            fs::OpenOptions,
            io::Write,
            process::Command,
            time::{SystemTime, UNIX_EPOCH},
        };

        let unique = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!(
            "darkrecomp-tv-extra-{}-{unique}",
            std::process::id()
        ));
        fs::create_dir(&dir).unwrap();
        let template = dir.join("template.ogg");
        let mpeg = dir.join("source.m2v");
        let ffmpeg = std::env::var_os("DARK_FFMPEG").unwrap_or_else(|| "ffmpeg".into());
        let synthesize = |source: &str, codec: &str, format: &str, frames: &str, path: &Path| {
            let mut command = Command::new(&ffmpeg);
            command.args([
                "-nostdin",
                "-hide_banner",
                "-loglevel",
                "error",
                "-filter_threads",
                "1",
                "-f",
                "lavfi",
                "-i",
                source,
                "-frames:v",
                frames,
                "-threads",
                "1",
                "-c:v",
                codec,
            ]);
            if codec == "libtheora" {
                command.args(["-g", "1"]);
            }
            let status = command.args(["-f", format]).arg(path).status().unwrap();
            assert!(status.success(), "synthetic {format} failed: {status}");
        };

        synthesize(
            "testsrc2=size=200x152:rate=25",
            "libtheora",
            "ogg",
            "8",
            &template,
        );
        let mut file = OpenOptions::new()
            .read(true)
            .write(true)
            .open(&template)
            .unwrap();
        theora::make_retail_compatible(&mut file).unwrap();
        drop(file);
        let legacy = dir.join("replacement.ogg");
        convert::encode_slot(&template, &template, &legacy, 1).unwrap();
        assert_eq!(
            theora::retail_frames(&mut source(&legacy).unwrap()).unwrap(),
            8
        );
        synthesize(
            "testsrc2=size=160x120:rate=30000/1001",
            "mpeg2video",
            "mpeg2video",
            "23",
            &mpeg,
        );
        let mut bytes = fs::read(&mpeg).unwrap();
        if !bytes.ends_with(&[0, 0, 1, 0xb7]) {
            bytes.extend_from_slice(&[0, 0, 1, 0xb7]);
            fs::OpenOptions::new()
                .write(true)
                .truncate(true)
                .open(&mpeg)
                .unwrap()
                .write_all(&bytes)
                .unwrap();
        }

        for scale in [1, 2] {
            let output = dir.join(format!("output-{scale}.ogg"));
            let args = [
                template.clone().into_os_string(),
                mpeg.clone().into_os_string(),
                output.clone().into_os_string(),
                "--scale".into(),
                scale.to_string().into(),
            ];
            run(&args).unwrap();
            let mut file = source(&output).unwrap();
            assert_eq!(theora::retail_frames(&mut file).unwrap(), 23);
            let encoded = media::parse_probe(&probe_text(&output, true).unwrap()).unwrap();
            assert_eq!((encoded.width, encoded.height), (200 * scale, 152 * scale));
            assert_eq!(encoded.fps, (30_000, 1001));
            assert_eq!(encoded.pixel_aspect, (76, 75));
            assert!(run(&args)
                .unwrap_err()
                .to_string()
                .contains("already exists"));
        }

        let truncated = dir.join("truncated.m2v");
        let output = dir.join("invalid.ogg");
        fs::write(&truncated, &bytes[..bytes.len() - 4]).unwrap();
        let args = [
            template.clone().into_os_string(),
            truncated.clone().into_os_string(),
            output.clone().into_os_string(),
        ];
        assert!(run(&args).unwrap_err().to_string().contains("sequence end"));
        assert!(!output.exists());

        for file in [
            legacy,
            template,
            mpeg,
            truncated,
            dir.join("output-1.ogg"),
            dir.join("output-2.ogg"),
        ] {
            fs::remove_file(file).unwrap();
        }
        fs::remove_dir(dir).unwrap();
    }

    #[test]
    fn elementary_probe_uses_independent_timing() {
        let metadata = "[STREAM]\ncodec_name=mpeg2video\ncodec_type=video\nwidth=512\nheight=344\npix_fmt=yuv420p\nr_frame_rate=30/1\nstart_time=N/A\nduration=N/A\n[/STREAM]\n[FORMAT]\nduration=N/A\n[/FORMAT]\n";
        let video = media::parse_elementary_video(metadata, 359.766667).unwrap();
        assert_eq!(video.duration, 359.766667);
        assert_eq!(video.start, 0.0);
        assert!(media::parse_probe(metadata).is_err());
    }
}
