"""Offline guard tests only: no compiler, CMake, profiler tool, or native app.

The external source/AOT collector is replaced by real small-file identities.
The merge executable boundary is replaced by a Python writer/error injector.
These tests establish guard/publication logic, not LLVM profile validity or the
coverage of the project's external dependency enumeration.
"""
from __future__ import annotations

import argparse
import contextlib
import copy
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import types
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("pgo_guard_subject", ROOT / "tools/profile_macos.py")
SUBJECT = importlib.util.module_from_spec(SPEC)
assert SPEC and SPEC.loader
SPEC.loader.exec_module(SUBJECT)
REAL_IDENTITY = SUBJECT.identity


def change_preserving_mtime(path: Path, content: bytes) -> None:
    before = path.stat()
    path.write_bytes(content)
    os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
    if path.stat().st_mtime_ns != before.st_mtime_ns:
        raise AssertionError("Fixture did not restore mtime")


class GuardTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="pgo offline test ")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.build = self.root / "generate"
        self.build.mkdir()
        (self.build / "CMakeCache.txt").write_text("DARK_PGO_MODE:STRING=GENERATE\n")
        self.binary = self.build / "DarkRecomp.app/Contents/MacOS/DarkRecomp"
        self.binary.parent.mkdir(parents=True)
        self.binary.write_bytes(b"unit fixture, never executable")
        self.inputs = {}
        for name in ("source", "generated", "clang", "profdata", "runtime"):
            path = self.root / name
            path.write_bytes(("fixture-" + name).encode())
            self.inputs[name] = path
        self.game = self.root / "original-game"
        self.game.mkdir()
        self.profile = self.root / "isolated-profile"
        self.raw = self.root / "training-raw"
        (self.build / "CMakeCache.txt").write_text(
            f"DARK_PGO_MODE:STRING=GENERATE\nDARK_PGO_RAW_DIR:PATH={self.raw}\n")
        self.resource = self.root / "resource-dir"
        runtime = self.resource / "lib/darwin/libclang_rt.profile_osx.a"
        runtime.parent.mkdir(parents=True)
        self.inputs["runtime"].rename(runtime)
        self.inputs["runtime"] = runtime
        self.scenario = self.root / "scenario.json"
        self.scenario_data = {
            "startup_included": True, "reset_used": False,
            "game_dir": str(self.game), "isolated_user_data_dir": str(self.profile),
            "argv": ["--user-data-dir", str(self.profile), "--game-dir", str(self.game)], "expected_exit_codes": [0, 5],
            "llvm_profile_file": str(self.raw / "train-%m-%p.profraw"),
        }
        self.scenario.write_text(json.dumps(self.scenario_data))
        self.training = self.root / "training.json"
        self.args = argparse.Namespace(root=self.root, build=self.build, aot_build=self.root,
            clang=self.inputs["clang"], profdata=self.inputs["profdata"], runtime=self.inputs["runtime"],
            resource_dir=self.resource,
            manifest=self.training, raw_dir=self.raw, scenario=self.scenario,
            output=self.root / "profiles", profile=None, source_only=False,
            run_result=self.root / "completed-run.json")
        self.native_inputs = self.build / "native_inputs.json"
        self.native_assets = self.build / "native_assets.manifest.json"
        self.native_assets.write_text('{"kind":"pure unit fixture"}')
        self.native_inputs.write_text(json.dumps(self.native_snapshot()))
        self.identity_patch = patch.object(SUBJECT, "identity", side_effect=self.file_identity)
        self.identity_patch.start()
        self.addCleanup(self.identity_patch.stop)
        self.tool_patch = patch.object(SUBJECT.subprocess, "run", side_effect=AssertionError("Native tool forbidden"))
        self.tool = self.tool_patch.start()
        self.addCleanup(self.tool_patch.stop)

    def file_identity(self, _args, source_only=False):
        result = {name: SUBJECT.file_record(path) for name, path in self.inputs.items()}
        own = self.native_snapshot()
        result.update(native_source_fingerprint=own["fingerprint"],
            native_source_snapshot_sha256=SUBJECT.encoded_hash(own),
            generate_build_native={"fingerprint": own["fingerprint"],
                "snapshot_sha256": SUBJECT.encoded_hash(own),
                "native_inputs": SUBJECT.file_record(self.native_inputs),
                "native_assets": SUBJECT.file_record(self.native_assets)})
        return result

    def native_snapshot(self):
        contents = {"inputs": {name: SUBJECT.digest(self.inputs[name]) for name in ("source", "generated")},
                    "generated_assets": {"kind": "pure unit fixture"}}
        return {"fingerprint": SUBJECT.encoded_hash(contents), **contents}

    def freeze(self):
        SUBJECT.freeze(self.args)
        self.raw_file = self.raw / "train-unit.profraw"
        self.raw_file.write_bytes(b"unit raw bytes, not an LLVM profile")
        self.run_data = {"completed": True, "training_binary_sha256": SUBJECT.digest(self.binary),
                         "argv": self.scenario_data["argv"], "native_exit": 0,
                         "llvm_profile_file": self.scenario_data["llvm_profile_file"],
                         "profile_write_calls": 1, "profile_write_result": 0}
        self.args.run_result.write_text(json.dumps(self.run_data))

    @staticmethod
    def fake_merge(arguments, **_kwargs):
        Path(arguments[arguments.index("-o") + 1]).write_bytes(b"unit merged bytes, not an LLVM profile")
        return subprocess.CompletedProcess(arguments, 0)

    def merged(self):
        self.freeze()
        self.tool.side_effect = self.fake_merge
        with contextlib.redirect_stdout(io.StringIO()):
            SUBJECT.merge(self.args)
        profile = next(self.args.output.glob("*.profdata"))
        verified = copy.copy(self.args)
        verified.profile = profile
        verified.manifest = profile.with_suffix(".manifest.json")
        return verified

    def test_valid_hash_manifest_round_trip(self):
        verified = self.merged()
        SUBJECT.verify(verified)
        manifest = json.loads(verified.manifest.read_text())
        self.assertEqual(verified.profile.stem, SUBJECT.digest(verified.profile))
        self.assertEqual(manifest["profile"]["sha256"], verified.profile.stem)
        self.assertEqual(self.tool.call_count, 1)

    def test_source_tool_and_generated_changes_with_restored_mtime(self):
        verified = self.merged()
        for name, path in self.inputs.items():
            with self.subTest(input=name):
                before = path.read_bytes()
                change_preserving_mtime(path, before + b"changed")
                with self.assertRaisesRegex(ValueError, "provenance changed"):
                    SUBJECT.verify(verified)
                change_preserving_mtime(path, before)
                SUBJECT.verify(verified)

    def test_raw_binary_and_attestation_changes_with_restored_mtime(self):
        verified = self.merged()
        for path in (self.raw_file, self.binary, self.args.run_result, self.training):
            with self.subTest(input=path.name):
                before = path.read_bytes()
                change_preserving_mtime(path, before + b" ")
                with self.assertRaisesRegex(ValueError, "provenance was changed"):
                    SUBJECT.verify(verified)
                change_preserving_mtime(path, before)
                SUBJECT.verify(verified)

    def test_additional_raw_profile_after_merge_is_rejected(self):
        verified = self.merged()
        (self.raw / "unrelated-test.profraw").write_bytes(b"test pollution")
        with self.assertRaisesRegex(ValueError, "raw file set"):
            SUBJECT.verify(verified)

    def test_profile_change_with_restored_mtime(self):
        verified = self.merged()
        change_preserving_mtime(verified.profile, b"different profile bytes")
        with self.assertRaisesRegex(ValueError, "digest filename"):
            SUBJECT.verify(verified)

    def test_generate_inputs_and_assets_attestation_changes_are_rejected(self):
        verified = self.merged()
        for path in (self.native_inputs, self.native_assets):
            with self.subTest(path=path.name):
                before = path.read_bytes()
                change_preserving_mtime(path, before + b" ")
                with self.assertRaisesRegex(ValueError, "provenance changed"):
                    SUBJECT.verify(verified)
                change_preserving_mtime(path, before)
                SUBJECT.verify(verified)

    def test_embedded_training_metadata_must_match_its_hashed_original(self):
        verified = self.merged()
        manifest = json.loads(verified.manifest.read_text())
        manifest["training"]["scenario"]["purpose"] = "changed only in embedded copy"
        verified.manifest.write_text(json.dumps(manifest))
        with self.assertRaisesRegex(ValueError, "Embedded training metadata"):
            SUBJECT.verify(verified)

    def test_configure_pinned_manifest_hash_is_enforced(self):
        verified = self.merged()
        verified.manifest_sha = SUBJECT.digest(verified.manifest)
        change_preserving_mtime(verified.manifest, verified.manifest.read_bytes() + b" ")
        with self.assertRaisesRegex(ValueError, "since CMake configuration"):
            SUBJECT.verify(verified)

    def test_wrong_profile_filename_rejected(self):
        verified = self.merged()
        wrong = verified.profile.with_name("0" * 64 + ".profdata")
        wrong.write_bytes(verified.profile.read_bytes())
        verified.profile = wrong
        with self.assertRaisesRegex(ValueError, "digest filename"):
            SUBJECT.verify(verified)

    def test_bad_run_rejected_before_external_merge(self):
        self.freeze()
        for key, value in (("completed", False), ("native_exit", 9),
                           ("training_binary_sha256", "0" * 64), ("argv", ["different"]),
                           ("llvm_profile_file", "test-discard/%m-%p.profraw"),
                           ("profile_write_calls", 0), ("profile_write_calls", 2),
                           ("profile_write_result", 1), ("profile_write_calls", True),
                           ("profile_write_result", False), ("native_exit", False)):
            with self.subTest(field=key):
                result = dict(self.run_data, **{key: value})
                self.args.run_result.write_text(json.dumps(result))
                with self.assertRaisesRegex(ValueError, "matching training-run"):
                    SUBJECT.merge(self.args)
                self.tool.assert_not_called()

    def test_mutation_during_merge_is_not_published(self):
        self.freeze()
        def race(arguments, **kwargs):
            self.fake_merge(arguments, **kwargs)
            change_preserving_mtime(self.raw_file, b"raw race")
        self.tool.side_effect = race
        with self.assertRaisesRegex(ValueError, "Raw data changed"):
            SUBJECT.merge(self.args)
        self.assertFalse(list(self.args.output.glob("*.profdata")))
        self.assertFalse(list(self.args.output.glob("*.manifest.json")))

    def test_source_mutation_during_merge_is_not_published(self):
        self.freeze()
        def race(arguments, **kwargs):
            self.fake_merge(arguments, **kwargs)
            change_preserving_mtime(self.inputs["source"], b"source race")
        self.tool.side_effect = race
        with self.assertRaisesRegex(ValueError, "provenance changed"):
            SUBJECT.merge(self.args)
        self.assertFalse(list(self.args.output.glob("*.profdata")))

    def test_new_raw_file_during_merge_is_not_silently_ignored(self):
        self.freeze()
        def race(arguments, **kwargs):
            self.fake_merge(arguments, **kwargs)
            (self.raw / "late.profraw").write_bytes(b"late raw")
        self.tool.side_effect = race
        with self.assertRaisesRegex(ValueError, "Raw data changed"):
            SUBJECT.merge(self.args)
        self.assertFalse(list(self.args.output.glob("*.profdata")))

    def test_training_manifest_mutation_during_merge_is_not_published(self):
        self.freeze()
        def race(arguments, **kwargs):
            self.fake_merge(arguments, **kwargs)
            change_preserving_mtime(self.training, self.training.read_bytes() + b" ")
        self.tool.side_effect = race
        with self.assertRaisesRegex(ValueError, "manifest attestation changed"):
            SUBJECT.merge(self.args)
        self.assertFalse(list(self.args.output.glob("*.profdata")))

    def test_merge_failure_is_not_published(self):
        self.freeze()
        self.tool.side_effect = subprocess.CalledProcessError(1, ["unit fake merge"])
        with self.assertRaises(subprocess.CalledProcessError):
            SUBJECT.merge(self.args)
        self.assertFalse(list(self.args.output.glob("*.profdata")))

    def test_game_directory_is_never_created_or_modified(self):
        for kind in ("profile", "raw", "manifest"):
            with self.subTest(kind=kind):
                args = copy.copy(self.args)
                scenario = dict(self.scenario_data)
                if kind == "profile":
                    scenario["isolated_user_data_dir"] = str(self.game / "profile")
                    scenario["argv"] = ["--user-data-dir", scenario["isolated_user_data_dir"]]
                elif kind == "raw":
                    args.raw_dir = self.game / "raw"
                else:
                    args.manifest = self.game / "manifest.json"
                self.scenario.write_text(json.dumps(scenario))
                (self.build / "CMakeCache.txt").write_text(
                    f"DARK_PGO_MODE:STRING=GENERATE\nDARK_PGO_RAW_DIR:PATH={args.raw_dir}\n")
                with self.assertRaisesRegex(ValueError, "original game"):
                    SUBJECT.freeze(args)
                self.assertEqual(list(self.game.iterdir()), [])

    def test_missing_explicit_isolation_is_rejected(self):
        self.scenario_data["argv"] = ["--test-mission", "NY1_Chinatown"]
        self.scenario.write_text(json.dumps(self.scenario_data))
        with self.assertRaisesRegex(ValueError, "explicit --user-data-dir"):
            SUBJECT.freeze(self.args)
        self.assertFalse(self.raw.exists())

    def test_unrelated_training_raw_directory_is_rejected(self):
        self.args.raw_dir = self.root / "other-raw"
        with self.assertRaisesRegex(ValueError, "declared training raw directory"):
            SUBJECT.freeze(self.args)
        self.assertFalse(self.args.raw_dir.exists())

    def test_missing_or_contradictory_game_argument_is_rejected(self):
        for arguments in (["--user-data-dir", str(self.profile)],
                          ["--user-data-dir", str(self.profile), "--game-dir", str(self.root)]):
            with self.subTest(argv=arguments):
                self.scenario_data["argv"] = arguments
                self.scenario.write_text(json.dumps(self.scenario_data))
                with self.assertRaisesRegex(ValueError, "--game-dir"):
                    SUBJECT.freeze(self.args)
        self.assertFalse(self.raw.exists())

    def test_boolean_expected_exit_codes_are_not_integers(self):
        self.scenario_data["expected_exit_codes"] = [False]
        self.scenario.write_text(json.dumps(self.scenario_data))
        with self.assertRaisesRegex(ValueError, "list of integers"):
            SUBJECT.freeze(self.args)

    def test_missing_or_wrong_profile_output_template_is_rejected(self):
        for template in ("", str(self.root / "other/%m-%p.profraw"), str(self.raw / "train.profraw")):
            with self.subTest(template=template):
                self.scenario_data["llvm_profile_file"] = template
                self.scenario.write_text(json.dumps(self.scenario_data))
                with self.assertRaisesRegex(ValueError, "LLVM_PROFILE_FILE"):
                    SUBJECT.freeze(self.args)

    def test_symlink_raw_profile_is_rejected(self):
        self.freeze()
        (self.raw / "alias.profraw").symlink_to(self.raw_file)
        with self.assertRaisesRegex(ValueError, "regular"):
            SUBJECT.merge(self.args)
        self.tool.assert_not_called()

    def test_training_manifest_cannot_be_overwritten(self):
        SUBJECT.freeze(self.args)
        with self.assertRaisesRegex(ValueError, "not overwritten"):
            SUBJECT.freeze(self.args)


class CompileCommandTests(unittest.TestCase):
    def test_real_flags_and_nonprofile_changes_are_checked(self):
        with tempfile.TemporaryDirectory(prefix="pgo commands ") as directory:
            root = Path(directory)
            aot = root / "shared-aot"
            build = root / "generate"
            build.mkdir()
            raw = build / "raw"
            profile = root / ("a" * 64 + ".profdata")
            rows = []
            def write(mode):
                (build / "CMakeCache.txt").write_text(
                    f"DARK_PGO_MODE:STRING={mode}\nDARK_PGO_RAW_DIR:PATH={raw}\nDARK_PGO_PROFILE:FILEPATH={profile}\n"
                    f"DARK_GENERATED_DIR:PATH={aot}\n")
                rows.clear()
                for target in SUBJECT.TARGETS:
                    flags = [f"-fprofile-generate={raw}", "-fprofile-update=atomic"] if mode == "GENERATE" else [f"-fprofile-use={profile}"]
                    rows.append({"file": str(root / (target + ".cpp")), "arguments": ["clang++", "-O3", "-ffp-contract=off",
                        *flags, "-o", f"CMakeFiles/{target}.dir/input.cpp.o"]})
                (build / "compile_commands.json").write_text(json.dumps(rows))
            write("GENERATE")
            generated = SUBJECT.commands(build, root, aot)
            write("USE")
            used = SUBJECT.commands(build, root, aot)
            self.assertEqual(generated, used)
            rows[0]["arguments"][1] = "-Ofast"
            (build / "compile_commands.json").write_text(json.dumps(rows))
            with self.assertRaisesRegex(ValueError, "provenance changed"):
                SUBJECT.require_identity({"commands": generated}, {"commands": SUBJECT.commands(build, root, aot)})
            write("USE")
            rows[0]["arguments"] = [x for x in rows[0]["arguments"] if not x.startswith("-fprofile-use=")]
            (build / "compile_commands.json").write_text(json.dumps(rows))
            with self.assertRaisesRegex(ValueError, "Missing/mixed USE"):
                SUBJECT.commands(build, root, aot)
            for mode, extra in (("GENERATE", "-fprofile-update=single"),
                                ("GENERATE", "-fprofile-instr-generate"),
                                ("USE", "-fprofile-update=single")):
                with self.subTest(mode=mode, flag=extra):
                    write(mode)
                    rows[0]["arguments"].append(extra)
                    (build / "compile_commands.json").write_text(json.dumps(rows))
                    with self.assertRaisesRegex(ValueError, "Missing/mixed"):
                        SUBJECT.commands(build, root, aot)
            write("GENERATE")
            rows.append({"file": str(root / "main.mm"), "arguments": ["clang++", "-fprofile-generate=x",
                "-o", "CMakeFiles/DarkRecomp.dir/main.mm.o"]})
            (build / "compile_commands.json").write_text(json.dumps(rows))
            with self.assertRaisesRegex(ValueError, "App/controller"):
                SUBJECT.commands(build, root, aot)


class ActualBuildSnapshotTests(unittest.TestCase):
    # Reuse file fixtures, but invoke the real identity implementation here.
    # Only external package/AOT enumeration is replaced; no native verification
    # subprocess can run. Compiler metadata parsing and both build calls are real.
    setUp = GuardTests.setUp
    file_identity = GuardTests.file_identity
    native_snapshot = GuardTests.native_snapshot
    def prepare(self, mode="GENERATE"):
        owner = self.root / "owner"
        owner.mkdir()
        (owner / "native_inputs.json").write_text(json.dumps(self.native_snapshot()))
        generated = self.root / "aot"
        generated.mkdir()
        for build in (owner, self.build):
            (build / "CMakeCache.txt").write_text(
                f"DARK_PGO_MODE:STRING={mode}\nDARK_GENERATED_DIR:PATH={generated}\n"
                "CMAKE_CACHE_MAJOR_VERSION:INTERNAL=4\nCMAKE_CACHE_MINOR_VERSION:INTERNAL=4\n"
                "CMAKE_CACHE_PATCH_VERSION:INTERNAL=4\nCMAKE_OSX_ARCHITECTURES:STRING=arm64\n"
                "CMAKE_OSX_DEPLOYMENT_TARGET:STRING=14.0\nCMAKE_BUILD_TYPE:STRING=Release\n")
        folder = self.build / "CMakeFiles/4.4.4"
        folder.mkdir(parents=True)
        for lang in ("CXX", "OBJCXX"):
            (folder / f"CMake{lang}Compiler.cmake").write_text(
                f'set(CMAKE_{lang}_COMPILER "{self.inputs["clang"]}")\n'
                f'set(CMAKE_{lang}_COMPILER_ID "AppleClang")\n'
                f'set(CMAKE_{lang}_COMPILER_VERSION "21.0.0")\n')
        self.args.aot_build = owner
        self.snapshot_calls = []
        def source_snapshot(_root, build):
            self.snapshot_calls.append(build)
            value = json.loads((build / "native_inputs.json").read_text())
            if value != self.native_snapshot():
                raise ValueError("Stale actual source snapshot")
            return value
        return types.SimpleNamespace(source_snapshot=source_snapshot,
            ppc_snapshot=lambda *_: {"fixture": "no native AOT verifier invoked"})

    def test_actual_generate_snapshot_is_checked_and_recorded(self):
        support = self.prepare()
        with patch.object(SUBJECT, "package_tools", return_value=support):
            identity = REAL_IDENTITY(self.args, source_only=True)
        self.assertEqual(self.snapshot_calls, [self.args.aot_build.resolve(), self.build.resolve()])
        self.assertEqual(identity["generate_build_native"]["fingerprint"], self.native_snapshot()["fingerprint"])
        self.assertEqual(identity["generate_build_native"]["native_inputs"], SUBJECT.file_record(self.native_inputs))
        self.tool.assert_not_called()

    def test_stale_generate_snapshot_cannot_borrow_current_owner(self):
        support = self.prepare()
        self.native_inputs.write_text('{"fingerprint":"old training build"}')
        with patch.object(SUBJECT, "package_tools", return_value=support):
            with self.assertRaisesRegex(ValueError, "Stale actual source"):
                REAL_IDENTITY(self.args, source_only=True)
        self.tool.assert_not_called()

    def test_fresh_use_build_does_not_require_unpublished_native_inputs(self):
        support = self.prepare("USE")
        self.native_inputs.unlink()
        self.native_assets.unlink()
        with patch.object(SUBJECT, "package_tools", return_value=support):
            identity = REAL_IDENTITY(self.args, source_only=True)
        self.assertEqual(self.snapshot_calls, [self.args.aot_build.resolve()])
        self.assertNotIn("generate_build_native", identity)
        self.tool.assert_not_called()

    def test_different_aot_directory_cannot_borrow_owner_provenance(self):
        support = self.prepare()
        path = self.build / "CMakeCache.txt"
        path.write_text(path.read_text().replace(str(self.root / "aot"), str(self.root / "different-aot")))
        with patch.object(SUBJECT, "package_tools", return_value=support):
            with self.assertRaisesRegex(ValueError, "exact AOT directory"):
                REAL_IDENTITY(self.args, source_only=True)

    def test_actual_compiler_driver_and_invocation_are_distinct_provenance(self):
        support = self.prepare()
        invocation = self.root / "clang++"
        invocation.symlink_to(self.inputs["clang"])
        self.args.clang = invocation
        with patch.object(SUBJECT, "package_tools", return_value=support):
            state = REAL_IDENTITY(self.args, source_only=True)
        self.assertEqual(state["clang_invocation"], str(invocation))
        self.assertEqual(state["clang_implementation"]["path"], str(self.inputs["clang"].resolve()))
        shim = self.root / "compiler-selector"
        shim.write_bytes(b"different tool selector shim")
        self.args.clang = shim
        with patch.object(SUBJECT, "package_tools", return_value=support):
            with self.assertRaisesRegex(ValueError, "actual compiler driver"):
                REAL_IDENTITY(self.args, source_only=True)

    def test_unrelated_profile_runtime_cannot_be_attested(self):
        support = self.prepare()
        self.args.resource_dir = self.root
        with patch.object(SUBJECT, "package_tools", return_value=support):
            with self.assertRaisesRegex(ValueError, "recorded compiler resource directory"):
                REAL_IDENTITY(self.args, source_only=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
