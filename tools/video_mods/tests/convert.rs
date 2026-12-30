use std::{env, fs, path::Path, process::Command};

fn ffmpeg() -> Command {
    let mut cmd = Command::new(env::var_os("DARK_FFMPEG").unwrap_or_else(|| "ffmpeg".into()));
    cmd.args(["-nostdin", "-loglevel", "error"]);
    cmd
}

#[test]
#[ignore = "requires FFmpeg with libtheora and ffprobe"]
fn converts_reference_timing_and_rejects_incompatible_output() {
    let lab = env::temp_dir()
        .canonicalize()
        .unwrap()
        .join(format!("darkrecomp-convert-{}", std::process::id()));
    fs::create_dir(&lab).unwrap();
    let game_slot = Path::new("Content/Videos/Theora/tv.ogg");
    let stock = lab.join(game_slot);
    fs::create_dir_all(stock.parent().unwrap()).unwrap();
    assert!(ffmpeg()
        .args([
            "-f",
            "lavfi",
            "-i",
            "testsrc2=s=64x48:r=24000/1001",
            "-frames:v",
            "24",
            "-c:v",
            "libtheora"
        ])
        .arg(&stock)
        .status()
        .unwrap()
        .success());

    let master = lab.join("authored clip.mkv");
    assert!(ffmpeg()
        .args([
            "-f",
            "lavfi",
            "-i",
            "testsrc2=s=160x90:r=30",
            "-f",
            "lavfi",
            "-i",
            "sine=frequency=440",
            "-t",
            "1",
            "-c:v",
            "ffv1",
            "-c:a",
            "pcm_s16le"
        ])
        .arg(&master)
        .status()
        .unwrap()
        .success());
    let output = lab.join("ready.ogg");
    let pack = lab.join("pack");
    let tool = || Command::new(env!("CARGO_BIN_EXE_darkrecomp-video-pack"));
    let convert = |original: &Path, input: &Path, dest: &Path, scale: &str| {
        tool()
            .arg("convert-theora")
            .args([original, input, dest])
            .args(["--scale", scale])
            .output()
            .unwrap()
    };
    let ok = convert(&stock, &master, &output, "2");
    assert!(
        ok.status.success(),
        "{}",
        String::from_utf8_lossy(&ok.stderr)
    );
    assert!(tool()
        .arg("create")
        .args([lab.as_path(), game_slot, &output, &pack])
        .status()
        .unwrap()
        .success());
    let info = fs::read_to_string(pack.join("media.txt")).unwrap();
    assert!(info.contains("width=128") && info.contains("height=96"));
    assert!(!info.contains("codec_type=audio"));

    let before = fs::read(&output).unwrap();
    assert!(!convert(&stock, &master, &output, "1").status.success());
    assert_eq!(fs::read(&output).unwrap(), before);
    let rejected = lab.join("rejected.ogg");
    assert!(!convert(&stock, &master, &rejected, "40").status.success());
    let short = lab.join("short.mkv");
    assert!(ffmpeg()
        .arg("-i")
        .arg(&master)
        .args(["-t", "0.5", "-c", "copy"])
        .arg(&short)
        .status()
        .unwrap()
        .success());
    assert!(!convert(&stock, &short, &rejected, "1").status.success());
    assert!(!rejected.exists());
    assert!(!fs::read_dir(&lab).unwrap().flatten().any(|e| e
        .file_name()
        .to_string_lossy()
        .starts_with(".darkrecomp-theora-")));
    fs::remove_dir_all(lab).unwrap();
}

#[test]
#[ignore = "requires FFmpeg with libtheora and ffprobe"]
fn imports_matching_m2v_clips_and_preserves_the_tv_picture_shape() {
    let lab = env::temp_dir()
        .canonicalize()
        .unwrap()
        .join(format!("darkrecomp-import-tv-{}", std::process::id()));
    let slots = lab.join("Content/Videos/Theora/DarknessTV/Xenon/MusicVideos");
    let source = lab.join("PS3 footage");
    let channel = source.join("Channel");
    fs::create_dir_all(&slots).unwrap();
    fs::create_dir_all(&channel).unwrap();
    let original = slots.join("First.ogg");
    assert!(ffmpeg()
        .args([
            "-f",
            "lavfi",
            "-i",
            "testsrc2=size=200x152:rate=25",
            "-frames:v",
            "25",
            "-vf",
            "setsar=19/20",
            "-c:v",
            "libtheora"
        ])
        .arg(&original)
        .status()
        .unwrap()
        .success());
    fs::copy(&original, slots.join("Second.ogg")).unwrap();
    let footage = channel.join("FIRST.M2V");
    assert!(ffmpeg()
        .args([
            "-f",
            "lavfi",
            "-i",
            "testsrc2=size=160x128:rate=25",
            "-frames:v",
            "25",
            "-c:v",
            "mpeg2video",
            "-f",
            "mpeg2video"
        ])
        .arg(&footage)
        .status()
        .unwrap()
        .success());
    fs::copy(&footage, channel.join("second.m2v")).unwrap();
    fs::write(source.join("BonusFilm.m2v"), b"unmatched").unwrap();
    let import = |pack: &Path| {
        Command::new(env!("CARGO_BIN_EXE_darkrecomp-video-pack"))
            .arg("import-tv")
            .args([&lab, &source, pack])
            .args(["--scale", "2"])
            .output()
            .unwrap()
    };

    let pack = lab.join("pack");
    let result = import(&pack);
    let log = String::from_utf8_lossy(&result.stderr);
    assert!(result.status.success(), "{log}");
    assert!(log.contains("BonusFilm.m2v"));
    let manifest = fs::read(pack.join("videos.tsv")).unwrap();
    let entries = darkrecomp_video_pack::parse(&manifest).unwrap();
    assert_eq!(entries.len(), 2);
    for (i, name) in ["first", "second"].iter().enumerate() {
        assert_eq!(
            entries[i].target,
            format!("content/videos/theora/darknesstv/xenon/musicvideos/{name}.ogg")
        );
        let file = pack.join(&entries[i].payload);
        assert_eq!(fs::metadata(&file).unwrap().len(), entries[i].bytes);
        assert_eq!(&fs::read(&file).unwrap()[28..38], b"\x80theora\x03\x02\0");
        let decoded = ffmpeg()
            .args(["-xerror", "-threads", "1", "-i"])
            .arg(&file)
            .args(["-f", "null", "-"])
            .output()
            .unwrap();
        assert!(
            decoded.status.success() && decoded.stderr.is_empty(),
            "{}",
            String::from_utf8_lossy(&decoded.stderr)
        );
    }
    let report = fs::read_to_string(pack.join("media.txt")).unwrap();
    assert_eq!(report.matches("sample_aspect_ratio=19:20").count(), 4);
    assert_eq!(report.matches("width=400").count(), 2);
    assert!(!import(&pack).status.success());
    assert_eq!(fs::read(pack.join("videos.tsv")).unwrap(), manifest);

    let duplicate = source.join("first.m2v");
    fs::copy(&footage, &duplicate).unwrap();
    let failed = lab.join("failed");
    let result = import(&failed);
    assert!(
        !result.status.success() && String::from_utf8_lossy(&result.stderr).contains("Ambiguous")
    );
    assert!(!failed.exists());
    fs::remove_file(duplicate).unwrap();
    fs::write(channel.join("second.m2v"), b"invalid video").unwrap();
    assert!(!import(&failed).status.success());
    assert!(!failed.join("videos.tsv").exists());
    fs::remove_dir_all(lab).unwrap();
}

#[test]
#[ignore = "requires FFmpeg with libtheora and ffprobe"]
fn bonus_tv_preserves_its_own_timing_and_encodes_independent_frames() {
    let lab = env::temp_dir()
        .canonicalize()
        .unwrap()
        .join(format!("darkrecomp-bonus-tv-{}", std::process::id()));
    fs::create_dir(&lab).unwrap();
    let clip = lab.join("reference.ogg");
    let template = lab.join("template.ogg");
    let input = lab.join("episode one.m2v");
    let output = lab.join("episode one.ogg");
    let tool = || Command::new(env!("CARGO_BIN_EXE_darkrecomp-video-pack"));
    assert!(ffmpeg()
        .args([
            "-f",
            "lavfi",
            "-i",
            // At this size testsrc2 can repeat pictures. FFmpeg 6 can omit
            // their packets, leaving the template shorter than its timeline.
            "testsrc2=s=64x48:r=25,negate=enable='mod(n,2)'",
            "-frames:v",
            "25",
            "-c:v",
            "libtheora",
        ])
        .arg(&clip)
        .status()
        .unwrap()
        .success());
    assert!(tool()
        .arg("convert-theora")
        .args([&clip, &clip, &template])
        .output()
        .unwrap()
        .status
        .success());
    assert!(ffmpeg()
        .args([
            "-f",
            "lavfi",
            "-i",
            "testsrc2=s=160x96:r=30000/1001",
            "-frames:v",
            "37",
            "-c:v",
            "mpeg2video",
            "-bf",
            "2",
        ])
        .arg(&input)
        .status()
        .unwrap()
        .success());
    let convert = || {
        tool()
            .arg("convert-tv-extra")
            .args([&template, &input, &output])
            .args(["--scale", "2"])
            .output()
            .unwrap()
    };
    // FFmpeg's elementary muxer can omit the sequence-end code that terminates
    // the disc files. Test both the truncated and complete forms.
    let mut stream = fs::read(&input).unwrap();
    const END: &[u8] = &[0, 0, 1, 0xb7];
    if stream.ends_with(END) {
        stream.truncate(stream.len() - END.len());
        fs::write(&input, &stream).unwrap();
    }
    let truncated = convert();
    let error = String::from_utf8_lossy(&truncated.stderr);
    assert!(
        !truncated.status.success() && error.contains("incomplete MPEG-2 video"),
        "{error}"
    );
    assert!(!output.exists());
    stream.extend_from_slice(END);
    fs::write(&input, stream).unwrap();
    let encoded = convert();
    assert!(
        encoded.status.success(),
        "{}",
        String::from_utf8_lossy(&encoded.stderr)
    );
    let probe = Command::new(env::var_os("DARK_FFPROBE").unwrap_or_else(|| "ffprobe".into()))
        .args([
            "-v",
            "error",
            "-show_entries",
            "frame=key_frame:stream=width,height,r_frame_rate,display_aspect_ratio",
            "-of",
            "default=noprint_wrappers=1",
        ])
        .arg(&output)
        .output()
        .unwrap();
    assert!(probe.status.success() && probe.stderr.is_empty());
    let fields = String::from_utf8(probe.stdout).unwrap();
    assert_eq!(fields.lines().filter(|s| *s == "key_frame=1").count(), 37);
    for field in [
        "width=128",
        "height=96",
        "r_frame_rate=30000/1001",
        "display_aspect_ratio=5:3",
    ] {
        assert!(
            fields.lines().any(|s| s == field),
            "{field} missing: {fields}"
        );
    }
    let before = fs::read(&output).unwrap();
    assert!(!convert().status.success());
    assert_eq!(fs::read(&output).unwrap(), before);
    fs::remove_dir_all(lab).unwrap();
}
