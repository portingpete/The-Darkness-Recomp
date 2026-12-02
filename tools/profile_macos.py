"""Freeze, merge and validate an isolated macOS IR-PGO development pilot.

Nothing runs merely by importing this file. The pilot includes startup; it never
resets counters while guest threads are active. Profile generation is diagnostic.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

TARGETS = ("DarkRecompPPC", "DarkRuntime", "DarkMacPlatform")
SCHEMA = 1


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def encoded_hash(value: object) -> str:
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()


def file_record(path: Path) -> dict:
    path = path.resolve(strict=True)
    if not path.is_file():
        raise ValueError(f"Not a file: {path}")
    return {"path": str(path), "sha256": digest(path), "bytes": path.stat().st_size}


def recorded_json(path: Path) -> tuple[dict, dict]:
    path = path.resolve(strict=True)
    payload = path.read_bytes()
    return json.loads(payload), {"path": str(path), "sha256": hashlib.sha256(payload).hexdigest(),
                                "bytes": len(payload)}


def publish(path: Path, value: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=".pgo-", dir=path.parent)
    try:
        with os.fdopen(fd, "w") as stream:
            json.dump(value, stream, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def cache(build: Path) -> dict[str, str]:
    result = {}
    for line in (build / "CMakeCache.txt").read_text().splitlines():
        match = re.match(r"([^/#][^:]*):[^=]+=(.*)$", line)
        if match:
            result[match[1]] = match[2]
    return result


def package_tools(root: Path):
    # Reuse the existing content-based native/assets/AOT verification boundary.
    sys.path.insert(0, str(root / "tools"))
    spec = importlib.util.spec_from_file_location("pgo_package_support", root / "tools/package_macos.py")
    if spec is None or spec.loader is None:
        raise ValueError("Cannot load existing package verification support")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def compiler_info(build: Path, values: dict, implementation: Path) -> dict:
    version = ".".join(values[f"CMAKE_CACHE_{part}_VERSION"] for part in ("MAJOR", "MINOR", "PATCH"))
    result = {}
    for language in ("CXX", "OBJCXX"):
        path = build / "CMakeFiles" / version / f"CMake{language}Compiler.cmake"
        text = path.read_text()
        fields = {}
        for key in ("COMPILER", "COMPILER_ID", "COMPILER_VERSION", "COMPILER_TARGET",
                    "COMPILER_APPLE_SYSROOT"):
            match = re.search(rf'set\(CMAKE_{language}_{key} "([^"\n]*)"\)', text)
            fields[key] = match[1] if match else ""
        if fields["COMPILER_ID"] != "AppleClang":
            raise ValueError("The pilot requires the recorded AppleClang toolchain")
        fields["driver"] = file_record(Path(fields["COMPILER"]))
        if Path(fields["COMPILER"]).resolve() != implementation.resolve():
            raise ValueError("Use the actual compiler driver directly for CXX/OBJCXX; a tool-selector shim is not implementation provenance")
        result[language] = fields
    return result


def commands(build: Path, root: Path, aot: Path) -> dict:
    rows = json.loads((build / "compile_commands.json").read_text())
    values = cache(build)
    if Path(values["DARK_GENERATED_DIR"]).resolve() != aot.resolve():
        raise ValueError("Selected libraries must use the verified owner's exact AOT directory")
    mode = values.get("DARK_PGO_MODE")
    result = {}
    replacements = sorted(((str(build.resolve()), "$BUILD"), (str(aot.resolve()), "$AOT"),
                           (str(root.resolve()), "$ROOT")), key=lambda x: len(x[0]), reverse=True)
    for row in rows:
        arguments = row.get("arguments") or shlex.split(row["command"])
        if any("CMakeFiles/DarkRecomp.dir/" in x for x in arguments):
            if any(x.startswith("-fprofile-") for x in arguments):
                raise ValueError("App/controller must remain uninstrumented in this pilot")
        target = next((t for t in TARGETS if any(f"CMakeFiles/{t}.dir/" in x for x in arguments)), None)
        if not target:
            continue
        if any(x.startswith("-flto") for x in arguments):
            raise ValueError("ThinLTO/LTO is outside this isolated pilot")
        profile_flags = [x for x in arguments if x.startswith("-fprofile-")]
        if mode == "GENERATE":
            expected = ["-fprofile-generate=" + values["DARK_PGO_RAW_DIR"], "-fprofile-update=atomic"]
            if sorted(profile_flags) != sorted(expected):
                raise ValueError(f"Missing/mixed atomic GENERATE flags: {target}")
        elif mode == "USE":
            if profile_flags != ["-fprofile-use=" + values["DARK_PGO_PROFILE"]]:
                raise ValueError(f"Missing/mixed USE profile flags: {target}")
        else:
            raise ValueError("Profile verification requires an explicit GENERATE/USE build")
        normalized = []
        for argument in arguments:
            if argument in profile_flags:
                continue
            for old, new in replacements:
                argument = argument.replace(old, new)
            normalized.append(argument)
        key = f"{target}:{Path(row['file']).resolve()}"
        for old, new in replacements:
            key = key.replace(old, new)
        if key in result and result[key] != normalized:
            raise ValueError(f"Conflicting compile commands: {key}")
        result[key] = normalized
    if not result or any(not any(k.startswith(t + ":") for k in result) for t in TARGETS):
        raise ValueError("Missing selected CPU-library compile commands")
    return result


def identity(args, source_only: bool = False) -> dict:
    root, build, owner = args.root.resolve(), args.build.resolve(), args.aot_build.resolve()
    support = package_tools(root)
    owner_cache = cache(owner)
    aot = Path(owner_cache["DARK_GENERATED_DIR"])
    # The AOT-owner baseline must be built from the same frozen project first.
    native = support.source_snapshot(root, owner)
    ppc = support.ppc_snapshot(root, owner, owner_cache)
    values = cache(build)
    generate_native = None
    if Path(values["DARK_GENERATED_DIR"]).resolve() != aot.resolve():
        raise ValueError("Selected libraries must use the verified owner's exact AOT directory")
    if values.get("DARK_PGO_MODE") == "GENERATE":
        # Validate the actual completed training build too. A current AOT owner
        # does not establish that the executable in a different build is current.
        own = support.source_snapshot(root, build)
        if own != native or "generated_assets" not in own:
            raise ValueError("Actual GENERATE native source/assets snapshot differs from the frozen owner")
        generate_native = {"fingerprint": own["fingerprint"], "snapshot_sha256": encoded_hash(own),
            "native_inputs": file_record(build / "native_inputs.json"),
            "native_assets": file_record(build / "native_assets.manifest.json")}
    result = {
        "native_source_fingerprint": native["fingerprint"],
        "native_source_snapshot_sha256": encoded_hash(native),
        "aot_snapshot_sha256": encoded_hash(ppc),
        "compiler": compiler_info(build, values, args.clang),
        "clang_invocation": str(args.clang.absolute()),
        "clang_implementation": file_record(args.clang),
        "profdata_tool": file_record(args.profdata),
        "profile_runtime": file_record(args.runtime),
        "compiler_resource_directory": str(args.resource_dir.resolve(strict=True)),
        "helper_sha256": digest(Path(__file__)),
        "collection": {"counter_update": "atomic", "startup_included": True,
                       "reset_used": False, "final_write": "__llvm_profile_write_file", "write_calls": 1},
        "targets": list(TARGETS),
        "architecture": values.get("CMAKE_OSX_ARCHITECTURES"),
        "deployment": values.get("CMAKE_OSX_DEPLOYMENT_TARGET"),
        "configuration": values.get("CMAKE_BUILD_TYPE"),
    }
    if args.runtime.resolve() != args.resource_dir.resolve() / "lib/darwin/libclang_rt.profile_osx.a":
        raise ValueError("Profile runtime must be the exact archive in the recorded compiler resource directory")
    if result["architecture"] != "arm64" or result["configuration"] != "Release":
        raise ValueError("Pilot requires the same arm64 Release configuration")
    if not source_only:
        result["library_commands"] = commands(build, root, aot)
    if generate_native is not None:
        result["generate_build_native"] = generate_native
    return result


def require_identity(recorded: dict, current: dict) -> None:
    for key, value in current.items():
        if recorded.get(key) != value:
            raise ValueError(f"Frozen training provenance changed: {key}")


def require_generate_attestation(identity: dict) -> None:
    own = identity["generate_build_native"]
    if (own["fingerprint"] != identity["native_source_fingerprint"]
            or own["snapshot_sha256"] != identity["native_source_snapshot_sha256"]):
        raise ValueError("Recorded GENERATE snapshot does not match frozen project scope")
    for key in ("native_inputs", "native_assets"):
        if file_record(Path(own[key]["path"])) != own[key]:
            raise ValueError("Actual GENERATE source/assets attestation changed")
    actual, _ = recorded_json(Path(own["native_inputs"]["path"]))
    if (actual.get("fingerprint") != own["fingerprint"]
            or encoded_hash(actual) != own["snapshot_sha256"]):
        raise ValueError("Actual GENERATE source snapshot content differs from its attestation")


def raw_profiles(folder: Path) -> list[dict]:
    files = sorted(folder.glob("*.profraw"))
    if not files or len(files) > 128 or any(x.is_symlink() or not x.is_file() or not x.stat().st_size for x in files):
        raise ValueError("Need 1..128 nonempty regular, finalized raw profiles from the declared run")
    return [file_record(path) for path in files]


def freeze(args) -> None:
    state = identity(args)
    require_generate_attestation(state)
    mode = cache(args.build).get("DARK_PGO_MODE")
    if mode != "GENERATE":
        raise ValueError("Freeze only a built GENERATE configuration")
    if args.manifest.exists():
        raise ValueError("Use a fresh manifest/run directory; training provenance is not overwritten")
    raw = args.raw_dir.resolve()
    if raw != Path(cache(args.build)["DARK_PGO_RAW_DIR"]).resolve():
        raise ValueError("Freeze must use the GENERATE build's declared training raw directory")
    if raw.exists() and any(raw.iterdir()):
        raise ValueError("Training raw directory must be empty before its one declared run")
    scenario = json.loads(args.scenario.read_text())
    if scenario.get("startup_included") is not True or scenario.get("reset_used") is not False:
        raise ValueError("First pilot includes startup and does not reset live counters")
    if not scenario.get("isolated_user_data_dir") or not scenario.get("argv") or not scenario.get("game_dir"):
        raise ValueError("Record isolated profile and exact training arguments")
    profile = Path(scenario["isolated_user_data_dir"])
    if not profile.is_absolute():
        raise ValueError("Isolated user-data directory must be absolute")
    profile = profile.resolve()
    game = Path(scenario["game_dir"]).resolve(strict=True)
    default = (Path.home() / "Library/Application Support/DarkRecomp").resolve()
    if (profile == default or default in profile.parents or profile == game
            or profile in game.parents or game in profile.parents):
        raise ValueError("Training profile must not be the default saves or original game directory")
    for output in (raw, args.manifest.resolve()):
        if output == game or game in output.parents or output == default or default in output.parents:
            raise ValueError("Training artifacts must stay outside original game data/default saves")
    argv = scenario["argv"]
    if (not isinstance(argv, list) or not all(isinstance(x, str) for x in argv)
            or argv.count("--user-data-dir") != 1):
        raise ValueError("Exactly one explicit --user-data-dir is required")
    at = argv.index("--user-data-dir")
    if at + 1 == len(argv) or Path(argv[at + 1]).resolve() != profile:
        raise ValueError("Recorded arguments do not select the isolated profile")
    if argv.count("--game-dir") != 1:
        raise ValueError("Exactly one explicit --game-dir is required for training provenance")
    at = argv.index("--game-dir")
    if at + 1 == len(argv) or Path(argv[at + 1]).resolve() != game:
        raise ValueError("Recorded --game-dir differs from the declared original game directory")
    exits = scenario.get("expected_exit_codes", [0])
    if not isinstance(exits, list) or not exits or any(type(code) is not int for code in exits):
        raise ValueError("Expected native exits must be a nonempty list of integers")
    template = scenario.get("llvm_profile_file", "")
    if (not isinstance(template, str) or Path(template).parent.resolve() != raw
            or "%m" not in Path(template).name or "%p" not in Path(template).name):
        raise ValueError("Record LLVM_PROFILE_FILE in the declared raw directory with %m and %p")
    raw.mkdir(parents=True, exist_ok=True)
    publish(args.manifest, {"schema": SCHEMA, "kind": "training-build", "identity": state,
        "training_binary": file_record(args.build / "DarkRecomp.app/Contents/MacOS/DarkRecomp"),
        "scenario": scenario, "raw_dir": str(raw), "reset_used": False,
        "scope_limits": "Selected project/native/generated source verified; existing AOT verifier does not claim every third-party or SDK header/library byte. Freeze those dependency environments separately before interpreting USE."})


def merge(args) -> None:
    training, training_record = recorded_json(args.manifest)
    if training.get("schema") != SCHEMA or training.get("kind") != "training-build":
        raise ValueError("Not a pilot training-build manifest")
    require_identity(training["identity"], identity(args))
    require_generate_attestation(training["identity"])
    if file_record(args.build / "DarkRecomp.app/Contents/MacOS/DarkRecomp") != training["training_binary"]:
        raise ValueError("Training executable changed")
    run, run_record = recorded_json(args.run_result)
    if (run.get("completed") is not True or run.get("training_binary_sha256") != training["training_binary"]["sha256"]
            or run.get("argv") != training["scenario"]["argv"]
            or run.get("llvm_profile_file") != training["scenario"]["llvm_profile_file"]
            or type(run.get("profile_write_calls")) is not int or run["profile_write_calls"] != 1
            or type(run.get("profile_write_result")) is not int or run["profile_write_result"] != 0
            or type(run.get("native_exit")) is not int
            or run.get("native_exit") not in training["scenario"].get("expected_exit_codes", [0])):
        raise ValueError("A completed matching training-run attestation is required")
    folder = Path(training["raw_dir"])
    raw = raw_profiles(folder)
    files = [Path(item["path"]) for item in raw]
    output = args.output.resolve()
    game = Path(training["scenario"]["game_dir"]).resolve()
    default = (Path.home() / "Library/Application Support/DarkRecomp").resolve()
    if output == game or game in output.parents or output == default or default in output.parents:
        raise ValueError("Merged artifacts must stay outside original game data/default saves")
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".pgo-", dir=args.output) as temporary:
        merged = Path(temporary) / "merged.profdata"
        subprocess.run([str(args.profdata), "merge", "--failure-mode=any", "-o", str(merged),
                        *(str(x) for x in files)], check=True)
        if raw_profiles(folder) != raw:
            raise ValueError("Raw data changed during merge; stop the training process first")
        require_identity(training["identity"], identity(args))
        if (file_record(Path(training["training_binary"]["path"])) != training["training_binary"]
                or file_record(args.run_result) != run_record
                or file_record(args.manifest) != training_record):
            raise ValueError("Training executable/run/manifest attestation changed during merge")
        sha = digest(merged)
        target = args.output / f"{sha}.profdata"
        if target.exists() and digest(target) != sha:
            raise ValueError("Existing digest-named profile was modified")
        os.replace(merged, target)
        manifest = {"schema": SCHEMA, "kind": "merged-profile",
            "profile": file_record(target), "training_manifest": training_record,
            "training": training, "raw_profiles": raw, "run_result": run_record}
        provenance = target.with_suffix(".manifest.json")
        if provenance.exists() and json.loads(provenance.read_text()) != manifest:
            raise ValueError("Existing profile provenance cannot be silently replaced")
        publish(provenance, manifest)
        print(target)


def verify(args) -> None:
    record, manifest_record = recorded_json(args.manifest)
    if getattr(args, "manifest_sha", None) and manifest_record["sha256"] != args.manifest_sha:
        raise ValueError("Merged provenance manifest changed since CMake configuration")
    if record.get("schema") != SCHEMA or record.get("kind") != "merged-profile":
        raise ValueError("Not a merged-profile provenance manifest")
    if (args.profile.suffix != ".profdata" or not re.fullmatch(r"[0-9a-f]{64}", args.profile.stem)
            or digest(args.profile) != args.profile.stem
            or args.profile.stem != record["profile"]["sha256"]):
        raise ValueError("Profile content/digest filename/manifest mismatch")
    require_identity(record["training"]["identity"], identity(args, args.source_only))
    require_generate_attestation(record["training"]["identity"])
    if raw_profiles(Path(record["training"]["raw_dir"])) != record["raw_profiles"]:
        raise ValueError("Training/raw provenance was changed or removed (including raw file set)")
    # Raw data stays a required local provenance input during this pilot.
    for item in record["raw_profiles"] + [record["training_manifest"], record["training"]["training_binary"], record["run_result"]]:
        if file_record(Path(item["path"])) != item:
            raise ValueError("Training/raw provenance was changed or removed")
    original, _ = recorded_json(Path(record["training_manifest"]["path"]))
    if original != record["training"]:
        raise ValueError("Embedded training metadata differs from the referenced frozen manifest")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("freeze", "merge", "verify"))
    for name in ("root", "build", "aot-build", "clang", "profdata", "runtime", "resource-dir", "manifest"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--raw-dir", type=Path)
    parser.add_argument("--scenario", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--profile", type=Path)
    parser.add_argument("--run-result", type=Path)
    parser.add_argument("--source-only", action="store_true")
    parser.add_argument("--manifest-sha", help="CMake-pinned provenance manifest content SHA256")
    args = parser.parse_args()
    if args.action == "freeze" and (args.raw_dir is None or args.scenario is None):
        parser.error("freeze requires --raw-dir and --scenario")
    if args.action == "merge" and (args.output is None or args.run_result is None):
        parser.error("merge requires --output and --run-result")
    if args.action == "verify" and args.profile is None:
        parser.error("verify requires --profile")
    {"freeze": freeze, "merge": merge, "verify": verify}[args.action](args)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"PGO pilot rejected: {error}")
