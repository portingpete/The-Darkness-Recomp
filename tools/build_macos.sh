#!/bin/bash
# Build the original PowerPC translation and the native Apple Silicon host.
set -euo pipefail

project_root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$project_root"
if [[ "$(uname -s)" != Darwin || "$(uname -m)" != arm64 ]]; then
    echo "DarkRecomp for macOS requires a native Apple Silicon shell." >&2
    exit 1
fi

jobs=4
build_type=Release
generate_only=0
toolchain_only=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --jobs) jobs="${2:?--jobs requires a positive integer}"; shift 2 ;;
        --debug) build_type=Debug; shift ;;
        --generate-only) generate_only=1; shift ;;
        --toolchain-only) toolchain_only=1; shift ;;
        --help)
            echo "Usage: tools/build_macos.sh [--jobs N] [--debug] [--generate-only | --toolchain-only]"
            echo "Requires Xcode Command Line Tools, Python 3.11+, CMake 3.24+, and Git."
            echo "Python/CMake in .venv/bin are used when available."
            echo "--toolchain-only builds/tests the translator without a game dump."
            exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done
if ! [[ "$jobs" =~ ^[1-9][0-9]*$ ]]; then
    echo "--jobs requires a positive integer" >&2
    exit 2
fi

if [[ -x "$project_root/.venv/bin/python" ]]; then
    python="$project_root/.venv/bin/python"
else
    python="$(command -v python3 || true)"
fi
if [[ -z "$python" ]] || ! "$python" -c 'import sys; sys.exit(sys.version_info < (3, 11))'; then
    echo "Install Python 3.11 or newer, then rerun this script." >&2
    exit 1
fi
if [[ -x "$project_root/.venv/bin/cmake" ]]; then
    cmake="$project_root/.venv/bin/cmake"
    ctest="$project_root/.venv/bin/ctest"
else
    cmake="$(command -v cmake || true)"
    ctest="$(command -v ctest || true)"
fi
if [[ -z "$cmake" || -z "$ctest" ]]; then
    echo "Install CMake 3.24 or newer (for example: python3 -m pip install cmake ninja)." >&2
    exit 1
fi
generator_options=(-G "Unix Makefiles")
if [[ -x "$project_root/.venv/bin/ninja" ]]; then
    generator_options=(-G Ninja "-DCMAKE_MAKE_PROGRAM=$project_root/.venv/bin/ninja")
elif command -v ninja >/dev/null 2>&1; then
    generator_options=(-G Ninja)
fi

build="$project_root/build_macos"
generator_root="$project_root/refs/UnleashedRecomp/tools/XenonRecomp"
common_options=("${generator_options[@]}" -DCMAKE_OSX_ARCHITECTURES=arm64
    -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "-DCMAKE_BUILD_TYPE=$build_type")

"$python" tools/setup_generator.py
"$cmake" -S "$generator_root" -B "$build/generator" "${common_options[@]}"
"$cmake" --build "$build/generator" --target XenonRecomp --parallel "$jobs"
# The instruction regressions execute the same SIMDe/NEON code used by the
# translated title, including saturation, packing, flags, and FPCR rounding.
"$cmake" -S tests/generator -B "$build/generator-tests" "${common_options[@]}"
"$cmake" --build "$build/generator-tests" --target GeneratorInstructionTests --parallel "$jobs"
"$ctest" --test-dir "$build/generator-tests" --output-on-failure --no-tests=error
if [[ "$toolchain_only" == 1 ]]; then
    exit 0
fi
"$python" tools/recompile.py --output "$build/generated" \
    --generator "$build/generator/XenonRecomp/XenonRecomp"
if [[ "$generate_only" == 1 ]]; then
    exit 0
fi

"$python" tools/build_xma_codec.py
"$cmake" -S "$project_root" -B "$build" "${common_options[@]}" \
    "-DPython3_EXECUTABLE=$python" "-DDARK_GENERATED_DIR=$build/generated" \
    -DBUILD_TESTING=ON
"$cmake" --build "$build" --parallel "$jobs"
"$ctest" --test-dir "$build" --output-on-failure --no-tests=error
