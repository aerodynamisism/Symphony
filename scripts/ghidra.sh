#!/usr/bin/env bash
# Ghidra as a reading tool for the guest image.
#
# The port runs the guest, and the guest's own decisions are the answer to every open question
# ("which pixel program is bound", "what builds this draw"), so the image is worth decompiling.
# This script keeps that workflow in one place:
#
#   scripts/ghidra.sh setup                 download and unpack Ghidra under third_party/ghidra
#   scripts/ghidra.sh import                unwrap eboot.bin and build analysis/ghidra (eboot.gpr)
#   scripts/ghidra.sh decompile 0x3a1ccd    decompile the function that contains that guest address
#   scripts/ghidra.sh findstring "render"   strings containing a substring, with the function using each
#   scripts/ghidra.sh run Name args...      run any script in tools/ghidra against the project
#
# The imported image is analysis/eboot.elf from tools/self2elf.py: the same container rules
# src/loader/self.c and src/boot/boot.c use, and PT_LOAD 0 at guest address 0, so a guest address
# is also the Ghidra address and no rebasing step is needed.
#
# Nothing here needs the game's keys: a dumped eboot already carries plaintext segments.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
GHIDRA_DIR="$ROOT/third_party/ghidra"
PROJECT_DIR="$ROOT/analysis/ghidra"
PROJECT_NAME="eboot"
# The program inside the project keeps the imported file's name, which is why this is not
# PROJECT_NAME: `-process` names a program, not a project.
PROGRAM="${GHIDRA_PROGRAM:-eboot.elf}"
IMAGE="$ROOT/analysis/eboot.elf"
SOURCE="${SOURCE:-$ROOT/Game/CUSA00743/eboot.bin}"
SCRIPT_PATH="$ROOT/tools/ghidra"
VERSION="${GHIDRA_VERSION:-12.2}"
RELEASE="Ghidra_${VERSION}_build"

find_ghidra() {
    if [ -n "${GHIDRA_HOME:-}" ] && [ -x "$GHIDRA_HOME/support/analyzeHeadless" ]; then
        echo "$GHIDRA_HOME"
        return 0
    fi
    local candidate
    for candidate in "$GHIDRA_DIR"/ghidra_*_PUBLIC; do
        if [ -x "$candidate/support/analyzeHeadless" ]; then
            echo "$candidate"
            return 0
        fi
    done
    return 1
}

need_ghidra() {
    local home
    if ! home="$(find_ghidra)"; then
        echo "ghidra: not installed. Run: scripts/ghidra.sh setup" >&2
        exit 1
    fi
    echo "$home"
}

case "${1:-}" in
setup)
    mkdir -p "$GHIDRA_DIR"
    if find_ghidra >/dev/null; then
        echo "ghidra: already unpacked at $(find_ghidra)"
        exit 0
    fi
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT
    url="$(curl -s "https://api.github.com/repos/NationalSecurityAgency/ghidra/releases/tags/$RELEASE" \
        | python3 -c 'import json,sys; d=json.load(sys.stdin); print(next(a["browser_download_url"] for a in d["assets"] if a["name"].endswith(".zip")))')"
    echo "ghidra: fetching $url"
    curl -sL -o "$tmp/ghidra.zip" "$url"
    unzip -q "$tmp/ghidra.zip" -d "$GHIDRA_DIR"
    echo "ghidra: unpacked at $(find_ghidra)"
    ;;
import)
    home="$(need_ghidra)"
    mkdir -p "$ROOT/analysis"
    python3 "$ROOT/tools/self2elf.py" "$SOURCE" "$IMAGE"
    mkdir -p "$PROJECT_DIR"
    echo "ghidra: importing $IMAGE into $PROJECT_DIR/$PROJECT_NAME.gpr (this takes a few minutes)"
    "$home/support/analyzeHeadless" "$PROJECT_DIR" "$PROJECT_NAME" \
        -import "$IMAGE" -overwrite -analysisTimeoutPerFile 1800
    echo "ghidra: project ready at $PROJECT_DIR/$PROJECT_NAME.gpr"
    ;;
decompile)
    shift
    home="$(need_ghidra)"
    "$home/support/analyzeHeadless" "$PROJECT_DIR" "$PROJECT_NAME" \
        -process "$PROGRAM" -noanalysis -scriptPath "$SCRIPT_PATH" -postScript DecompileAt.java "$@"
    ;;
findstring)
    shift
    home="$(need_ghidra)"
    "$home/support/analyzeHeadless" "$PROJECT_DIR" "$PROJECT_NAME" \
        -process "$PROGRAM" -noanalysis -scriptPath "$SCRIPT_PATH" -postScript SearchString.java "$@"
    ;;
run)
    shift
    home="$(need_ghidra)"
    script="${1:?usage: scripts/ghidra.sh run <ScriptName> [args...]}"
    shift
    "$home/support/analyzeHeadless" "$PROJECT_DIR" "$PROJECT_NAME" \
        -process "$PROGRAM" -noanalysis -scriptPath "$SCRIPT_PATH" -postScript "$script" "$@"
    ;;
*)
    sed -n '2,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
    exit 1
    ;;
esac
