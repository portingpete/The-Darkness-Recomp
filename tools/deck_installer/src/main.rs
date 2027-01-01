//! Steam Deck desktop wizard. The existing Python installer owns file updates.
use std::env;
use std::ffi::OsString;
use std::fs::{self, File, OpenOptions};
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::time::{SystemTime, UNIX_EPOCH};

type Result<T> = std::result::Result<T, String>;
const TITLE: &str = "The Darkness Recomp — Steam Deck setup";
const HELP: &str = "The Darkness Recomp Steam Deck installer\n\n\
Open to set up your extracted Xbox 360 dump and play. Open again to play the existing install.\n\
Requires Python 3.10+, and KDialog or Zenity for the graphical wizard.\n\
The installer downloads verified UMU/GE-Proton tools. First play may download Steam Runtime.\n\
Use a writable Linux filesystem such as ext4. Supply your own extracted game files.\n\n\
Options:\n\
  --source DIR          Extracted release (default: bundled AppImage payload)\n\
  --game-dir DIR        Owned dump containing default.xex, Content and System\n\
  --game PATH           Either the extracted directory or its default.xex\n\
  --rom FILE            The extracted default.xex in the owned dump\n\
  --install-dir DIR     Portable root for setup and play (alias: --build-dir)\n\
                        Defaults to RECOMPLAUNCHER_DATA/linux-install when managed,\n\
                        The-Darkness-Recomp-data beside the AppImage or data under AppRun\n\
  --user-data-dir DIR   Play with a specific game profile\n\
  --installed-profile   Play an external dump with the existing installed saves\n\
  --setup               Run setup even for an installed game (also used for updates)\n\
  --choose-install-dir  Pick a custom installation parent in Desktop Mode\n\
  --play                Start the game after setup, or play the installed game\n\
  --fullscreen / --windowed  Play with the selected display mode\n\
  --gpu MODE            high-performance, system or power-saving\n\
  --frame-queue MODE    buffered (default) or paced (experimental)\n\
  --app-poll MODE       yield (default), notify (experimental) or original\n\
  --shader-workers N    limit startup shader helpers (0 to 3, default 3)\n\
  --controller MODE     auto, xinput (Steam Input) or dualsense\n\
  --mouse-smoothing MODE   on or off\n\
  --texture-storage MODE   rgba or original-bc (experimental)\n\
  --invincible / --infinite-ammo  Enable one or both combat assists for this run\n\
  -- [ARGS...]          Play and forward game flags, e.g. -- --fullscreen --fps 60\n\
                        Supply only one game path. Relative paths use the caller's folder.\n\
  --umu-archive FILE    Verified local UMU archive for offline setup\n\
  --proton-archive FILE Verified local GE-Proton archive for offline setup\n\
  --skip-download      Fail if pinned tool archives are unavailable\n\
  --yes                Noninteractive setup with --game-dir or --rom; add --play to play afterward\n\
  --help               Show this help\n";

#[derive(Default, Debug)]
struct Options {
    source: Option<PathBuf>,
    game: Option<PathBuf>,
    wine_game: bool,
    install: Option<PathBuf>,
    umu: Option<PathBuf>,
    proton: Option<PathBuf>,
    skip_download: bool,
    yes: bool,
    setup: bool,
    play: bool,
    choose_install: bool,
    game_args: Vec<OsString>,
    help: bool,
}

fn path_argument(flag: &OsString, args: &mut impl Iterator<Item = OsString>) -> Result<PathBuf> {
    let value = args.next().unwrap_or_default();
    if value.is_empty() || value.to_string_lossy().starts_with("--") {
        return Err(format!("Missing path for {}", flag.to_string_lossy()));
    }
    Ok(PathBuf::from(value))
}

fn wine_path(path: &Path) -> bool {
    let bytes = path.as_os_str().as_encoded_bytes();
    bytes.starts_with(br"\\")
        || matches!(bytes, [drive, b':', b'/' | b'\\', ..] if drive.is_ascii_alphabetic())
}

// Avoid canonicalizing (which hides links) or requiring the file to exist.
fn from_caller(path: &Path) -> Result<PathBuf> {
    env::current_dir()
        .map(|cwd| cwd.join(path))
        .map_err(|e| format!("Cannot resolve {}: {e}", path.display()))
}

fn parse(args: impl IntoIterator<Item = OsString>) -> Result<Options> {
    let mut options = Options::default();
    let mut args = args.into_iter();
    let mut tail = false;
    while let Some(arg) = args.next() {
        let field = match arg.to_str() {
            Some("--game-dir" | "--game" | "--rom") => {
                if options.game.is_some() || options.wine_game {
                    return Err("Select the game once with --game-dir, --game or --rom.".into());
                }
                let mut path = path_argument(&arg, &mut args)?;
                if tail && wine_path(&path) {
                    // These can only be resolved by the installed Wine prefix.
                    options.wine_game = true;
                    options.game_args.extend([arg, path.into_os_string()]);
                    continue;
                }
                if arg != "--game-dir"
                    && path
                        .file_name()
                        .is_some_and(|s| s.eq_ignore_ascii_case("default.xex"))
                {
                    path.pop();
                } else if arg == "--rom" {
                    return Err("Use --rom with an extracted default.xex.".into());
                }
                if path.as_os_str().is_empty() {
                    path.push(".");
                }
                options.game = Some(path);
                continue;
            }
            Some(
                "--user-data-dir" | "--build-dir" | "--audio-pack" | "--video-pack"
                | "--texture-pack" | "--dump-textures" | "--preview-frame" | "--trace-renderer"
                | "--frame-timeline" | "--test-input" | "--test-quit-file",
            ) if tail || arg == "--user-data-dir" => {
                options.play = true;
                let mut path = path_argument(&arg, &mut args)?;
                if path.is_relative() && !wine_path(&path) {
                    path = from_caller(&path)?;
                }
                options.game_args.extend([arg, path.into_os_string()]);
                continue;
            }
            _ if tail => {
                options.game_args.push(arg);
                continue;
            }
            Some("--source") => &mut options.source,
            Some("--install-dir" | "--build-dir") => &mut options.install,
            Some("--setup") => {
                options.setup = true;
                continue;
            }
            Some("--play") => {
                options.play = true;
                continue;
            }
            Some(
                "--fullscreen"
                | "--windowed"
                | "--invincible"
                | "--infinite-ammo"
                | "--installed-profile",
            ) => {
                options.play = true;
                options.game_args.push(arg);
                continue;
            }
            Some(
                "--gpu" | "--controller" | "--mouse-smoothing" | "--texture-storage" | "--app-poll"
                | "--frame-queue" | "--shader-workers",
            ) => {
                let mode = args.next().unwrap_or_default();
                let valid = matches!(
                    (arg.to_str(), mode.to_str()),
                    (
                        Some("--gpu"),
                        Some("high-performance" | "system" | "power-saving")
                    ) | (Some("--controller"), Some("auto" | "xinput" | "dualsense"))
                        | (Some("--mouse-smoothing"), Some("on" | "off"))
                        | (Some("--texture-storage"), Some("rgba" | "original-bc"))
                        | (Some("--frame-queue"), Some("buffered" | "paced"))
                        | (Some("--app-poll"), Some("yield" | "notify" | "original"))
                        | (Some("--shader-workers"), Some("0" | "1" | "2" | "3"))
                );
                if !valid {
                    return Err(format!(
                        "Invalid or missing value for {}. Use --help.",
                        arg.to_string_lossy()
                    ));
                }
                options.play = true;
                options.game_args.extend([arg, mode]);
                continue;
            }
            Some("--choose-install-dir") => {
                options.choose_install = true;
                continue;
            }
            Some("--") => {
                options.play = true;
                tail = true;
                continue;
            }
            Some("--umu-archive") => &mut options.umu,
            Some("--proton-archive") => &mut options.proton,
            Some("--skip-download") => {
                options.skip_download = true;
                continue;
            }
            Some("--yes") => {
                options.yes = true;
                continue;
            }
            Some("--help" | "-h") => {
                options.help = true;
                continue;
            }
            _ => {
                return Err(format!(
                    "Unknown option: {}. Use --help.",
                    arg.to_string_lossy()
                ))
            }
        };
        let path = path_argument(&arg, &mut args)?;
        if field.replace(path).is_some() {
            return Err(format!("Repeated option: {}", arg.to_string_lossy()));
        }
    }
    if options.choose_install && (options.install.is_some() || options.yes) {
        return Err(
            "--choose-install-dir requires interactive setup without --install-dir.".into(),
        );
    }
    if options.game_args.iter().any(|arg| arg == "--prepare")
        && options.game.is_none()
        && !options.wine_game
    {
        return Err("--prepare requires an explicit --game-dir, --game or --rom.".into());
    }
    if options
        .game_args
        .iter()
        .any(|arg| arg == "--installed-profile")
        && (options.game.is_none() && !options.wine_game
            || options.setup
            || options.game_args.iter().any(|arg| {
                matches!(
                    arg.to_str(),
                    Some("--setup" | "--prepare" | "--user-data-dir" | "--build-dir")
                )
            }))
    {
        return Err(
            "Use --installed-profile for play with a game path and no other profile option.".into(),
        );
    }
    Ok(options)
}

fn program(name: &str) -> Option<PathBuf> {
    env::split_paths(&env::var_os("PATH").unwrap_or_default())
        .map(|path| path.join(name))
        .find(|path| executable(path))
}

fn executable(path: &Path) -> bool {
    if !path.is_file() {
        return false;
    }
    #[cfg(unix)]
    {
        use std::ffi::CString;
        use std::os::raw::{c_char, c_int};
        use std::os::unix::ffi::OsStrExt;
        extern "C" {
            fn access(path: *const c_char, mode: c_int) -> c_int;
        }
        let Ok(path) = CString::new(path.as_os_str().as_bytes()) else {
            return false;
        };
        // This unprivileged installer must skip PATH entries its user cannot
        // execute, including ACL restrictions. X_OK is 1 on POSIX systems.
        // SAFETY: CString owns a live, NUL-terminated path for the entire call;
        // access only reads it and does not retain the pointer.
        unsafe { access(path.as_ptr(), 1) == 0 }
    }
    #[cfg(not(unix))]
    {
        true
    }
}

#[derive(Clone, Debug)]
enum Dialog {
    Kde(PathBuf),
    Zenity(PathBuf),
}

// KDialog labels can interpret rich text. Selected filenames must stay text.
fn markup(text: &str) -> String {
    text.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
        .replace('\n', "<br/>")
}

impl Dialog {
    fn detect() -> Option<Self> {
        program("kdialog")
            .map(Self::Kde)
            .or_else(|| program("zenity").map(Self::Zenity))
    }

    fn command(&self) -> Command {
        let mut cmd = match self {
            Self::Kde(path) | Self::Zenity(path) => Command::new(path),
        };
        cmd.arg("--title").arg(TITLE);
        cmd
    }

    fn choose(&self, title: &str, initial: &Path) -> Result<Option<PathBuf>> {
        let mut cmd = self.command();
        match self {
            Self::Kde(_) => {
                cmd.arg("--getexistingdirectory")
                    .arg(initial)
                    .arg("--title")
                    .arg(title);
            }
            Self::Zenity(_) => {
                let mut initial = initial.as_os_str().to_os_string();
                initial.push("/");
                cmd.args(["--file-selection", "--directory", "--title"])
                    .arg(title)
                    .arg("--filename")
                    .arg(initial);
            }
        }
        let output = cmd
            .output()
            .map_err(|e| format!("Cannot open folder picker: {e}"))?;
        if output.status.code() == Some(1) {
            return Ok(None);
        }
        if !output.status.success() {
            return Err("The folder picker failed. Run this installer in Desktop Mode.".into());
        }
        let text = String::from_utf8(output.stdout)
            .map_err(|_| "Folder picker returned a non-UTF-8 path")?;
        let text = text.strip_suffix('\n').unwrap_or(&text);
        let text = text.strip_suffix('\r').unwrap_or(text);
        if text.is_empty() {
            return Ok(None);
        }
        Ok(Some(PathBuf::from(text)))
    }

    fn confirm(&self, text: &str) -> Result<bool> {
        let mut cmd = self.command();
        match self {
            Self::Kde(_) => {
                cmd.arg("--yesno").arg(markup(text)).args([
                    "--yes-label",
                    "Install",
                    "--no-label",
                    "Cancel",
                ]);
            }
            Self::Zenity(_) => {
                cmd.args(["--question", "--no-markup", "--text"])
                    .arg(text)
                    .args(["--ok-label=Install", "--cancel-label=Cancel"]);
            }
        }
        let status = cmd
            .status()
            .map_err(|e| format!("Cannot open confirmation: {e}"))?;
        match status.code() {
            Some(0) => Ok(true),
            Some(1) => Ok(false),
            Some(2) if matches!(self, Self::Kde(_)) => Ok(false),
            _ => Err("The confirmation dialog failed.".into()),
        }
    }

    fn message(&self, text: &str, error: bool) {
        let mut cmd = self.command();
        match self {
            Self::Kde(_) => {
                cmd.arg(if error { "--error" } else { "--msgbox" })
                    .arg(markup(text));
            }
            Self::Zenity(_) => {
                cmd.arg(if error { "--error" } else { "--info" })
                    .args(["--no-markup", "--text"])
                    .arg(text);
            }
        }
        let _ = cmd.status();
    }

    fn progress(&self, install: &Path) -> Progress {
        let text = format!("Installing The Darkness Recomp. Downloads and copying can take several minutes.\n\nDestination: {}", install.display());
        // Zenity stays alive until its input closes. KDialog's progressbar instead
        // returns a D-Bus address; use qdbus to close that separate dialog.
        match self {
            Self::Zenity(_) => {
                let mut cmd = self.command();
                cmd.args([
                    "--progress",
                    "--pulsate",
                    "--no-cancel",
                    "--auto-close",
                    "--no-markup",
                    "--text",
                ])
                .arg(text)
                .stdin(Stdio::piped())
                .stdout(Stdio::null())
                .stderr(Stdio::null());
                Progress::Child(cmd.spawn().ok())
            }
            Self::Kde(_) => {
                let dbus = [
                    "qdbus",
                    "qdbus6",
                    "qdbus-qt6",
                    "/usr/lib/qt6/bin/qdbus",
                    "/usr/lib/qt5/bin/qdbus",
                ]
                .iter()
                .find_map(|name| program(name));
                if let Some(dbus) = dbus {
                    if let Ok(output) = self
                        .command()
                        .arg("--progressbar")
                        .arg(markup(&text))
                        .arg("0")
                        .output()
                    {
                        let address = String::from_utf8_lossy(&output.stdout)
                            .split_whitespace()
                            .map(String::from)
                            .collect::<Vec<_>>();
                        if output.status.success() && address.len() == 2 {
                            // The setup engine safely preserves partial work,
                            // but has no interactive cancellation protocol.
                            let hidden = Command::new(&dbus)
                                .args(&address)
                                .args(["showCancelButton", "false"])
                                .stdout(Stdio::null())
                                .stderr(Stdio::null())
                                .status();
                            if matches!(hidden, Ok(status) if status.success()) {
                                return Progress::Dbus {
                                    program: dbus,
                                    address,
                                };
                            }
                            let _ = Command::new(&dbus)
                                .args(&address)
                                .arg("close")
                                .stdout(Stdio::null())
                                .stderr(Stdio::null())
                                .spawn();
                        }
                    }
                }
                // Desktop notifications can outlive kdialog's process. Keep this
                // fallback brief; only the D-Bus progressbar is closeable below.
                let notice = format!("Setup has started.\n\nDestination: {}", install.display());
                let child = self
                    .command()
                    .arg("--passivepopup")
                    .arg(markup(&notice))
                    .arg("10")
                    .stdout(Stdio::null())
                    .stderr(Stdio::null())
                    .spawn()
                    .ok();
                Progress::Child(child)
            }
        }
    }
}

enum Progress {
    Child(Option<Child>),
    Dbus {
        program: PathBuf,
        address: Vec<String>,
    },
}

impl Drop for Progress {
    fn drop(&mut self) {
        match self {
            Self::Child(Some(child)) => {
                // Do not wait indefinitely on a GUI process during shutdown.
                if child.stdin.take().is_some() {
                    // Zenity --auto-close consumes EOF. Let it finish the dialog
                    // and release its resources before falling back to termination.
                    for _ in 0..20 {
                        if matches!(child.try_wait(), Ok(Some(_))) {
                            return;
                        }
                        std::thread::sleep(std::time::Duration::from_millis(25));
                    }
                }
                let _ = child.kill();
                let _ = child.wait();
            }
            Self::Dbus { program, address } => {
                let _ = Command::new(program)
                    .args(address)
                    .arg("close")
                    .stdout(Stdio::null())
                    .stderr(Stdio::null())
                    .spawn();
            }
            _ => {}
        }
    }
}

fn bundled_source() -> Result<PathBuf> {
    let executable = env::current_exe().map_err(|e| e.to_string())?;
    let bin = executable
        .parent()
        .ok_or("Cannot find installer directory")?;
    Ok(bin.join("../share/darkrecomp/release"))
}

fn managed_profile() -> Option<PathBuf> {
    env::var_os("RECOMPLAUNCHER_DATA")
        .filter(|p| !p.is_empty())
        .map(PathBuf::from)
}

fn portable_install() -> Result<PathBuf> {
    if let Some(data) = managed_profile() {
        require_absolute(&data, "RECOMPLAUNCHER_DATA")?;
        return Ok(data.join("linux-install"));
    }
    if let Some(image) = env::var_os("APPIMAGE") {
        let image = PathBuf::from(image);
        require_absolute(&image, "AppImage")?;
        return Ok(image
            .parent()
            .ok_or("Missing AppImage directory")?
            .join("The-Darkness-Recomp-data"));
    }
    let binary = env::current_exe().map_err(|e| e.to_string())?;
    let appdir = binary.ancestors().nth(3).ok_or("Missing AppDir")?;
    Ok(appdir.join("data"))
}

fn installed_game_args(options: &Options) -> Vec<OsString> {
    let mut args = Vec::new();
    if let Some(game) = &options.game {
        args.push(OsString::from("--game-dir"));
        args.push(game.as_os_str().to_owned());
    }
    args.extend_from_slice(&options.game_args);
    args
}

fn ensure_update_complete(install: &Path) -> Result<()> {
    // Setup publishes the marker before replacing release files and removes
    // it only after the complete manifest. An old manifest can still exist.
    match fs::symlink_metadata(install.join(".darkrecomp-update")) {
        Ok(_) => Err(
            "Linux installation incomplete. Rerun --setup with the same source before playing."
                .into(),
        ),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(()),
        Err(e) => Err(format!("Cannot verify installation state: {e}")),
    }
}

fn play(install: &Path, args: &[OsString]) -> Result<()> {
    ensure_update_complete(install)?;
    let mut command = Command::new(install.join("play-linux.sh"));
    command.current_dir(install).args(args);
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        Err(format!(
            "Cannot start the installed game: {}",
            command.exec()
        ))
    }
    #[cfg(not(unix))]
    {
        let status = command.status().map_err(|e| e.to_string())?;
        std::process::exit(status.code().unwrap_or(1))
    }
}

fn require_absolute(path: &Path, label: &str) -> Result<()> {
    if !path.is_absolute() {
        return Err(format!(
            "{label} must be an absolute path: {}",
            path.display()
        ));
    }
    Ok(())
}

fn regular(path: &Path) -> bool {
    fs::symlink_metadata(path)
        .map(|m| m.is_file() && m.len() > 0)
        .unwrap_or(false)
}

// Match the Windows filename policy used by setup_linux.py and Launch.sh.
// Preserve the actual Linux spelling when showing Steam's target path.
fn release_binary(root: &Path) -> Result<PathBuf> {
    let directory = root.join("build_native/Release");
    let mut found = None;
    for item in fs::read_dir(&directory)
        .map_err(|e| format!("Cannot read release folder {}: {e}", directory.display()))?
    {
        let item = item.map_err(|e| e.to_string())?;
        if item
            .file_name()
            .to_string_lossy()
            .eq_ignore_ascii_case("DarkRecomp.exe")
        {
            if found.is_some() {
                return Err(format!(
                    "Multiple files match DarkRecomp.exe in {}",
                    directory.display()
                ));
            }
            found = Some(item.path());
        }
    }
    found.filter(|path| regular(path)).ok_or_else(|| {
        format!(
            "The release is incomplete. Expected a regular DarkRecomp.exe in {}",
            directory.display()
        )
    })
}

fn check_source(source: &Path) -> Result<()> {
    for name in ["tools/setup_linux.py", "Launch.sh"] {
        if !regular(&source.join(name)) {
            return Err(format!(
                "The bundled release is incomplete: {}",
                source.join(name).display()
            ));
        }
    }
    release_binary(source)?;
    Ok(())
}

fn check_game(game: &Path) -> Result<()> {
    // setup_linux.py handles case-insensitive dump names and checks the full tree.
    let entries =
        fs::read_dir(game).map_err(|e| format!("Cannot read game dump {}: {e}", game.display()))?;
    let mut found = [false; 3];
    for entry in entries {
        let entry = entry.map_err(|e| e.to_string())?;
        let name = entry.file_name().to_string_lossy().to_lowercase();
        let kind = entry.file_type().map_err(|e| e.to_string())?;
        match name.as_str() {
            "default.xex" => found[0] = regular(&entry.path()),
            "content" => found[1] = kind.is_dir(),
            "system" => found[2] = kind.is_dir(),
            _ => {}
        }
    }
    if !found.iter().all(|value| *value) {
        return Err("Select the complete extracted Xbox 360 dump folder containing default.xex, Content and System. An ISO alone cannot be installed.".into());
    }
    Ok(())
}

fn python() -> Result<PathBuf> {
    let path = program("python3")
        .ok_or("Python 3.10+ is required. Run in Steam Deck Desktop Mode with Python installed.")?;
    let status = Command::new(&path)
        .args([
            "-I",
            "-c",
            "import sys; sys.exit(0 if sys.version_info >= (3,10) else 1)",
        ])
        .status()
        .map_err(|e| format!("Cannot run Python: {e}"))?;
    if !status.success() {
        return Err("Python 3.10 or newer is required.".into());
    }
    Ok(path)
}

fn private_install(path: &Path) -> bool {
    let Ok(metadata) = fs::symlink_metadata(path) else {
        return false;
    };
    if !metadata.is_dir() {
        return false;
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::MetadataExt;
        extern "C" {
            fn geteuid() -> u32;
        }
        // SAFETY: geteuid reads the process identity and takes no arguments.
        metadata.uid() == unsafe { geteuid() } && metadata.mode() & 0o077 == 0
    }
    #[cfg(not(unix))]
    {
        true
    }
}

// Check from the filesystem root down. symlink_metadata on the leaf alone
// would already have traversed a link in a parent. Setup may create the
// missing suffix, so check again before writing the log or invoking play.
fn no_install_links(path: &Path) -> Result<()> {
    let mut prefix = PathBuf::new();
    for component in path.components() {
        prefix.push(component);
        match fs::symlink_metadata(&prefix) {
            Ok(metadata) if metadata.is_symlink() => {
                return Err(format!(
                    "Refusing an installation symlink: {}",
                    prefix.display()
                ));
            }
            Ok(_) => {}
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
            Err(e) => return Err(format!("Cannot inspect {}: {e}", prefix.display())),
        }
    }
    Ok(())
}

fn installed(install: &Path) -> Result<bool> {
    no_install_links(install)?;
    if !private_install(install) || !regular(&install.join("LINUX_SETUP.json")) {
        return Ok(false);
    }
    installed_binary(install)?;
    Ok(true)
}

fn installed_binary(install: &Path) -> Result<PathBuf> {
    ensure_update_complete(install)?;
    let manifest = install.join("LINUX_SETUP.json");
    if !regular(&manifest) {
        return Err(format!(
            "Linux installation incomplete. Rerun --setup to restore {}",
            manifest.display()
        ));
    }
    let game = install.join("game");
    for launcher in [install.join("play-linux.sh"), game.join("Launch.sh")] {
        no_install_links(&launcher)?;
        if !regular(&launcher) || !executable(&launcher) {
            return Err(format!(
                "Linux installation incomplete. Rerun --setup to restore {}",
                launcher.display()
            ));
        }
    }
    no_install_links(&game.join("build_native/Release"))?;
    release_binary(&game).map_err(|e| format!("{e}. Rerun --setup to repair the installation."))
}

fn log_file(install: &Path) -> Result<(PathBuf, File)> {
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|e| e.to_string())?
        .as_nanos();
    let directory = install.join(format!("darkrecomp-setup-{}-{stamp}", std::process::id()));
    #[allow(unused_mut)]
    let mut builder = fs::DirBuilder::new();
    #[cfg(unix)]
    {
        use std::os::unix::fs::DirBuilderExt;
        builder.mode(0o700);
    }
    builder
        .create(&directory)
        .map_err(|e| format!("Cannot create setup log folder: {e}"))?;
    let path = directory.join("install.log");
    let file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(&path)
        .map_err(|e| e.to_string())?;
    Ok((path, file))
}

fn setup_command(
    python: &Path,
    source: &Path,
    game: &Path,
    install: &Path,
    options: &Options,
) -> Command {
    let mut cmd = Command::new(python);
    let engine = if options.source.is_some() {
        source.join("tools/setup_linux.py")
    } else {
        source.parent().unwrap_or(source).join("setup_linux.py")
    };
    cmd.arg("-I")
        .arg(engine)
        .arg("--source")
        .arg(source)
        .arg("--game-dir")
        .arg(game)
        .arg("--install-dir")
        .arg(install);
    if let Some(path) = &options.umu {
        cmd.arg("--umu-archive").arg(path);
    }
    if let Some(path) = &options.proton {
        cmd.arg("--proton-archive").arg(path);
    }
    if options.skip_download {
        cmd.arg("--skip-download");
    }
    cmd
}

fn desktop_string(text: &str) -> String {
    text.replace('\\', "\\\\")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

fn desktop_arg(path: &Path) -> String {
    let mut escaped = String::from("\"");
    for ch in path.to_string_lossy().chars() {
        if matches!(ch, '\\' | '"' | '`' | '$') {
            escaped.push('\\');
        }
        if ch == '%' {
            escaped.push('%');
        }
        escaped.push(ch);
    }
    escaped.push('"');
    // Desktop entry string escaping is a separate pass from Exec quoting.
    desktop_string(&escaped)
}

fn desktop_text(install: &Path) -> String {
    format!("[Desktop Entry]\nType=Application\nName=The Darkness (DarkRecomp)\nExec={}\nPath={}\nIcon=applications-games\nTerminal=false\nCategories=Game;\n",
        desktop_arg(&install.join("play-linux.sh")), desktop_string(&install.join("game").to_string_lossy()))
}

fn shortcut(install: &Path) -> Result<PathBuf> {
    let path = install.join("Play-The-Darkness.desktop");
    let text = desktop_text(install);
    if let Ok(metadata) = fs::symlink_metadata(&path) {
        if !metadata.is_file() || fs::read_to_string(&path).ok().as_deref() != Some(&text) {
            return Err(format!(
                "Preserved an existing different launcher: {}",
                path.display()
            ));
        }
        return Ok(path);
    }
    let mut options = OpenOptions::new();
    options.write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o755);
    }
    use std::io::Write;
    options
        .open(&path)
        .and_then(|mut file| file.write_all(text.as_bytes()))
        .map_err(|e| format!("Cannot create launcher {}: {e}", path.display()))?;
    Ok(path)
}

fn log_tail(path: &Path) -> String {
    use std::io::{Seek, SeekFrom};
    let Ok(mut file) = File::open(path) else {
        return String::new();
    };
    let _ = file
        .seek(SeekFrom::End(-4096))
        .or_else(|_| file.seek(SeekFrom::Start(0)));
    let mut bytes = Vec::new();
    let _ = file.take(4096).read_to_end(&mut bytes);
    String::from_utf8_lossy(&bytes).into_owned()
}

fn run(mut options: Options, gui: Option<&Dialog>) -> Result<()> {
    if options
        .game_args
        .iter()
        .any(|arg| arg == "--installed-profile")
        && managed_profile().is_some()
    {
        return Err("Use --installed-profile without RECOMPLAUNCHER_DATA.".into());
    }
    // Resolve the input against the caller before play() changes to the install
    // directory. Keep links visible for the installer's own validation.
    if let Some(game) = &mut options.game {
        if game.is_relative() {
            *game = from_caller(game)?;
        }
    }
    let portable = match &options.install {
        Some(path) => path.clone(),
        None => portable_install()?,
    };
    require_absolute(&portable, "Installation folder")?;
    let setup_requested = options.setup
        || options.source.is_some()
        || options.game.is_some()
        || options.umu.is_some()
        || options.proton.is_some()
        || options.skip_download
        || options.choose_install;
    let play_after = options.play || (!setup_requested && !options.yes);
    if (play_after || (options.game.is_some() && !options.yes))
        && !options.setup
        && options.source.is_none()
        && options.umu.is_none()
        && options.proton.is_none()
        && !options.skip_download
        && !options.choose_install
        && installed(&portable)?
    {
        // An existing build can play an explicitly selected dump in place.
        // Never silently substitute the old copy when the selection is invalid.
        if let Some(game) = &options.game {
            require_absolute(game, "Game dump")?;
            check_game(game)?;
        }
        return play(&portable, &installed_game_args(&options));
    }
    if options.wine_game {
        return Err("First setup requires the Linux path to the game dump.".into());
    }
    let source = options
        .source
        .clone()
        .map(Ok)
        .unwrap_or_else(bundled_source)?;
    require_absolute(&source, "Release folder")?;
    check_source(&source)?;
    let python = python()?;
    let home = env::var_os("HOME")
        .map(PathBuf::from)
        .unwrap_or_else(env::temp_dir);
    let game = match options.game.clone() {
        Some(path) => path,
        None if options.yes => return Err("First setup needs --game-dir or --rom.".into()),
        None => match gui
            .ok_or("KDialog or Zenity is required for the folder picker")?
            .choose(
                "Choose your extracted Xbox 360 dump (default.xex, Content, System)",
                &home,
            )? {
            Some(path) => path,
            None => return Ok(()),
        },
    };
    require_absolute(&game, "Game dump")?;
    check_game(&game)?;
    let install = match options.install.clone() {
        Some(path) => path,
        None if !options.choose_install
            && (options.source.is_none() || options.yes || managed_profile().is_some()) =>
        {
            portable
        }
        None => match gui.ok_or("KDialog or Zenity is required for the folder picker")?
            .choose("Choose a parent folder — The-Darkness-Recomp will be created here (Linux filesystem)", &home)? {
                Some(path) => path.join("The-Darkness-Recomp"), None => return Ok(()),
            },
    };
    require_absolute(&install, "Installation folder")?;
    no_install_links(&install)?;
    for path in [&options.umu, &options.proton].into_iter().flatten() {
        require_absolute(path, "Offline archive")?;
    }
    if !options.yes {
        let text = format!("Install The Darkness Recomp?\n\nYour extracted dump:\n{}\n\nInstallation folder:\n{}\n\nSetup copies your dump and downloads verified UMU and GE-Proton tools (several GB of free space and an internet connection are needed). Use ext4 or another Linux filesystem. Existing saves and settings are preserved. Steam Runtime may download on first play.", game.display(), install.display());
        if !gui.ok_or("KDialog or Zenity is required. Use --yes with explicit paths for noninteractive setup.")?.confirm(&text)? { return Ok(()); }
    }
    println!("Installing to {}", install.display());
    let progress = gui.map(|gui| gui.progress(&install));
    let mut command = setup_command(&python, &source, &game, &install, &options);
    let output = command
        .output()
        .map_err(|e| format!("Cannot start setup: {e}"))?;
    drop(progress);
    no_install_links(&install)?;
    // The backend validates the destination before creating its private root.
    // Surface preflight errors directly when it rejected the selected folder.
    if !private_install(&install) {
        return Err(format!(
            "Setup could not prepare a private installation folder.\n{}",
            String::from_utf8_lossy(&output.stderr)
        ));
    }
    let (log, mut file) = log_file(&install)?;
    file.write_all(&output.stdout)
        .and_then(|_| file.write_all(&output.stderr))
        .map_err(|e| e.to_string())?;
    drop(file);
    println!("Setup log: {}", log.display());
    if !output.status.success() {
        return Err(format!(
            "Installation failed ({}).\n\n{}\n\nFull log: {}",
            output.status,
            log_tail(&log),
            log.display()
        ));
    }
    let binary =
        installed_binary(&install).map_err(|e| format!("{e}\nFull log: {}", log.display()))?;
    let launcher = shortcut(&install)?;
    if play_after {
        // Use the same explicit dump as subsequent launches. Switching to
        // the installed copy here also changes Launch.sh's default profile.
        return play(&install, &installed_game_args(&options));
    }
    let text = format!("Installation complete.\n\nOpen the same AppImage or AppRun to play. For a custom destination, pass --install-dir again or open this shortcut:\n{}\n\nFor Steam Gaming Mode, add this file as a Non-Steam Game:\n{}\nSet Start In to:\n{}\nChoose an installed Proton tool under Properties > Compatibility and use Steam Input's Gamepad template.\nFor existing RecompLauncher or UMU prefix saves, see the profile instructions in STEAM_DECK.md before playing through Steam.\n\nSetup log: {}", launcher.display(), binary.display(), install.join("game").display(), log.display());
    println!("{text}");
    if let Some(gui) = gui {
        gui.message(&text, false);
    }
    Ok(())
}

fn main() {
    let parsed = parse(env::args_os().skip(1));
    if matches!(&parsed, Ok(options) if options.help) {
        print!("{HELP}");
        return;
    }
    let gui = if matches!(&parsed, Ok(options) if options.yes) {
        None
    } else {
        Dialog::detect()
    };
    let result = parsed.and_then(|options| run(options, gui.as_ref()));
    if let Err(error) = result {
        eprintln!("{error}");
        if let Some(gui) = gui {
            gui.message(&error, true);
        }
        std::process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::OsStr;

    #[test]
    fn options_preserve_paths_without_shell_parsing() {
        let path = "/run/media/deck/My $Games `x` 100% & \"quoted\"";
        let options = parse(
            [
                "--game-dir",
                path,
                "--source",
                "/payload",
                "--install-dir",
                "/home/deck/game",
                "--yes",
            ]
            .map(OsString::from),
        )
        .unwrap();
        let cmd = setup_command(
            Path::new("python3"),
            Path::new("/payload"),
            options.game.as_ref().unwrap(),
            options.install.as_ref().unwrap(),
            &options,
        );
        let script = Path::new("/payload").join("tools/setup_linux.py");
        assert_eq!(
            cmd.get_args().collect::<Vec<_>>(),
            vec![
                OsStr::new("-I"),
                script.as_os_str(),
                OsStr::new("--source"),
                OsStr::new("/payload"),
                OsStr::new("--game-dir"),
                OsStr::new(path),
                OsStr::new("--install-dir"),
                OsStr::new("/home/deck/game")
            ]
        );
    }

    #[test]
    fn launcher_controls_reach_the_game_without_manual_argument_separators() {
        let values = [
            "--controller",
            "xinput",
            "--gpu",
            "system",
            "--mouse-smoothing",
            "on",
            "--texture-storage",
            "original-bc",
            "--frame-queue",
            "paced",
            "--app-poll",
            "notify",
            "--shader-workers",
            "0",
            "--invincible",
            "--infinite-ammo",
        ];
        let options = parse(values.map(OsString::from)).unwrap();
        assert!(options.play);
        assert_eq!(installed_game_args(&options), values.map(OsString::from));
        for flag in [
            "--controller",
            "--gpu",
            "--mouse-smoothing",
            "--texture-storage",
            "--frame-queue",
            "--app-poll",
            "--shader-workers",
        ] {
            assert!(parse([flag, "--play"].map(OsString::from)).is_err());
            assert!(parse([flag].map(OsString::from)).is_err());
        }
        assert!(parse(["--frame-queue", "buffered"].map(OsString::from)).is_ok());
        for value in ["1", "2", "3", "4", "-1", "2x", "00"] {
            let options = parse(["--shader-workers", value].map(OsString::from));
            assert_eq!(options.is_ok(), matches!(value, "1" | "2" | "3"));
        }
        for flag in ["--game", "--rom"] {
            let local = parse([flag, "default.xex"].map(OsString::from)).unwrap();
            assert_eq!(local.game.as_deref(), Some(Path::new(".")));
        }
    }

    #[test]
    fn installed_play_honors_external_game_selection() {
        let options =
            parse(["--rom", "/media/game/default.xex", "--installed-profile"].map(OsString::from))
                .unwrap();
        assert!(options.play);
        assert_eq!(
            installed_game_args(&options),
            ["--game-dir", "/media/game", "--installed-profile"].map(OsString::from)
        );
        let folder = "/mnt/Game files & 100% %x";
        let xex = format!("{folder}/default.xex");
        for (flag, path) in [
            ("--game-dir", folder),
            ("--rom", xex.as_str()),
            ("--game", xex.as_str()),
        ] {
            let options =
                parse([flag, path, "--play", "--fullscreen"].map(OsString::from)).unwrap();
            assert_eq!(
                installed_game_args(&options),
                ["--game-dir", folder, "--fullscreen"].map(OsString::from)
            );
        }
        let options = parse(["--play", "--windowed"].map(OsString::from)).unwrap();
        assert_eq!(
            installed_game_args(&options),
            [OsString::from("--windowed")]
        );
    }

    #[test]
    fn invalid_cli_is_rejected_before_work() {
        for args in [
            vec!["--unknown"],
            vec!["--source"],
            vec!["--source", "--yes"],
            vec!["--source", "/a", "--source", "/b"],
            vec!["--game", "a", "--", "--game-dir", "b"],
            vec!["--", "--rom", "default.xex", "--game", "b"],
            vec!["--", "--audio-pack", "--fullscreen"],
            vec!["--user-data-dir", "--play"],
            vec!["--", "--prepare"],
            vec!["--installed-profile"],
            vec!["--game", "owned", "--setup", "--installed-profile"],
            vec!["--game", "owned", "--installed-profile", "--", "--prepare"],
            vec![
                "--game",
                "owned",
                "--installed-profile",
                "--user-data-dir",
                "other",
            ],
            vec![
                "--game",
                "owned",
                "--installed-profile",
                "--",
                "--build-dir",
                "other",
            ],
        ] {
            assert!(parse(args.into_iter().map(OsString::from)).is_err());
        }
    }

    #[test]
    fn forwarded_paths_keep_their_base_and_the_two_build_dir_meanings() {
        let opts = parse(
            [
                "--build-dir",
                "install",
                "--",
                "--game",
                "default.xex",
                "--build-dir",
                "my profile",
                "--audio-pack",
                r"D:\new sounds",
            ]
            .map(OsString::from),
        )
        .unwrap();
        assert_eq!(opts.install.as_deref(), Some(Path::new("install")));
        assert_eq!(opts.game.as_deref(), Some(Path::new(".")));
        assert_eq!(
            opts.game_args[1],
            env::current_dir().unwrap().join("my profile").as_os_str()
        );
        assert_eq!(opts.game_args[3], r"D:\new sounds");
        let wine = ["--game-dir", r"Z:\Game folder"].map(OsString::from);
        let opts = parse([OsString::from("--")].into_iter().chain(wine.clone())).unwrap();
        assert_eq!(opts.game_args, wine);
        assert!(opts.game.is_none());
    }

    #[test]
    fn desktop_escapes_field_codes_and_both_quoting_layers() {
        assert_eq!(desktop_arg(Path::new("/a b")), r#""/a b""#);
        assert_eq!(desktop_arg(Path::new("/100%")), r#""/100%%""#);
        assert_eq!(desktop_arg(Path::new("/$x")), r#""/\\$x""#);
        assert_eq!(desktop_arg(Path::new("/\"x\"")), r#""/\\"x\\"""#);
        assert_eq!(desktop_arg(Path::new(r"/a\b")), r#""/a\\\\b""#);
        assert_eq!(desktop_string("a\nb\tc\rd\\e"), "a\\nb\\tc\\rd\\\\e");
    }

    #[test]
    fn dialog_labels_escape_markup_from_filenames() {
        assert_eq!(markup("<&>\"\n"), "&lt;&amp;&gt;&quot;<br/>");
    }
}
