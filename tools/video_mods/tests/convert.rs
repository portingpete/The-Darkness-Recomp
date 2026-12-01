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
