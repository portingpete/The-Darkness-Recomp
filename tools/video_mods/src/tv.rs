use super::{
    absolute, convert, finish_pack, ordinary, report_clip, start_pack, target_path, Entry, Result,
    MAX_ENTRIES, USAGE,
};
use std::{
    collections::BTreeMap,
    ffi::OsString,
    fs,
    path::{Path, PathBuf},
};

// The PS3 and Xbox trees can group channels differently. Match only unique
// filenames and retain the Xbox tree's exact path for the guest manifest.
fn clips_by_name(root: &Path, extension: &str) -> Result<BTreeMap<String, Vec<PathBuf>>> {
    let mut directories = vec![root.to_owned()];
    let mut clips = BTreeMap::<String, Vec<PathBuf>>::new();
    while let Some(dir) = directories.pop() {
        ordinary(&dir)?;
        for child in fs::read_dir(&dir)? {
            let path = child?.path();
            let metadata = fs::symlink_metadata(&path)?;
            #[cfg(windows)]
            {
                use std::os::windows::fs::MetadataExt;
                if metadata.file_attributes() & 0x400 != 0 {
                    continue;
                }
            }
            if metadata.is_dir() {
                directories.push(path);
            } else if metadata.is_file()
                && path
                    .extension()
                    .and_then(|v| v.to_str())
                    .is_some_and(|v| v.eq_ignore_ascii_case(extension))
            {
                let stem = path
                    .file_stem()
                    .unwrap()
                    .to_string_lossy()
                    .to_ascii_lowercase();
                clips.entry(stem).or_default().push(path);
            }
        }
    }
    Ok(clips)
}

pub(super) fn import(args: &[OsString]) -> Result<()> {
    let scale = convert::scale_option(args.get(3..).ok_or(USAGE)?)?;
    let game = absolute(Path::new(&args[0]))?;
    let input = absolute(Path::new(&args[1]))?;
    let output = absolute(Path::new(&args[2]))?;
    ordinary(output.parent().ok_or("pack parent missing")?)?;
    if output.try_exists()? {
        return Err("choose a new pack directory".into());
    }
    let stock = clips_by_name(&game.join("Content/Videos/Theora/DarknessTV"), "ogg")?;
    let mut matches = Vec::new();
    for (name, inputs) in clips_by_name(&input, "m2v")? {
        let Some(slots) = stock.get(&name) else {
            for path in inputs {
                eprintln!("No matching Xbox TV slot for {}", path.display());
            }
            continue;
        };
        let ([slot], [source]) = (&slots[..], &inputs[..]) else {
            return Err(format!("Ambiguous TV clip {name} ({} Xbox slots, {} source files). Use convert-theora with an explicit pair.", slots.len(), inputs.len()).into());
        };
        let relative = slot
            .strip_prefix(&game)?
            .to_str()
            .ok_or("Xbox TV path must be ASCII")?;
        let (target, _) = target_path(relative)?;
        matches.push((target, slot, source.clone()));
    }
    if matches.is_empty() {
        return Err("no .m2v files matched an existing Xbox TV clip".into());
    }
    if matches.len() > MAX_ENTRIES {
        return Err("more than 128 TV clips matched".into());
    }

    let mut report = start_pack(&output)?;
    let mut entries = Vec::new();
    for (target, slot, source) in matches {
        let payload = format!("video-{}.ogg", entries.len() + 1);
        let encoded = convert::encode_slot(slot, &source, &output.join(&payload), scale)
            .map_err(|error| format!("{} -> {target}: {error}", source.display()))?;
        let entry = Entry {
            target,
            payload,
            bytes: encoded.bytes,
        };
        report_clip(
            &mut report,
            Some(&entry),
            &encoded.stock_probe,
            &encoded.authored_probe,
            false,
        )?;
        entries.push(entry);
    }
    finish_pack(&output, report, &entries)?;
    println!(
        "Imported {} TV clip(s). Set DARK_VIDEO_MOD_DIR to {} before launch.",
        entries.len(),
        output.display()
    );
    Ok(())
}
