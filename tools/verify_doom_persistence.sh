#!/usr/bin/env bash
# Verify that a normal Linux build preserves an installed Doom port and data,
# and what a Windows program leaves: a program installed under drive_c, the
# user's documents and win32.reg (WIN32_WORDPAD_ROADMAP.md, WP10). The default
# WAD is a deterministic fixture; pass --wad for a real IWAD. The Windows files
# are stand-ins unless --wordpad names the user's WordPad folder; even then they
# go only into the temporary copy of the image, removed on exit.
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
SOURCE_ROOT="${SAVANXP_OUTPUT_ROOT:-$ROOT/build}"
case "$SOURCE_ROOT" in
    /*) ;;
    *) SOURCE_ROOT="$ROOT/$SOURCE_ROOT" ;;
esac
PYTHON="${SAVANXP_PYTHON:-python3}"
WAD_PATH=""
WORDPAD_DIR=""
DOCUMENTS_DIR=""
JOBS="${SAVANXP_JOBS:-2}"

usage() {
    cat <<'EOF'
Usage: tools/verify_doom_persistence.sh [options]

Options:
  --wad PATH   Use a real WAD instead of the deterministic fixture.
  --wordpad DIR
               Install the user's own wordpad.exe and system32/mfc42u.dll,
               mfc42loc.dll from DIR (SAVANXP_WIN32_WORDPAD) instead of a
               stand-in, into the temporary image only.
  --documents DIR
               Take Sesion.rtf, Sesion.txt and win32.reg from DIR, as WordPad
               wrote them, instead of stand-ins.
  --jobs N     Parallelism for the isolated base build (default: 2).
  -h, --help   Show this help.
EOF
}

while (($#)); do
    case "$1" in
        --wad)
            (($# >= 2)) || { echo "verify-doom: --wad requires a value" >&2; exit 2; }
            WAD_PATH=$2
            shift 2
            ;;
        --wordpad)
            (($# >= 2)) || { echo "verify-doom: --wordpad requires a value" >&2; exit 2; }
            WORDPAD_DIR=$2
            shift 2
            ;;
        --documents)
            (($# >= 2)) || { echo "verify-doom: --documents requires a value" >&2; exit 2; }
            DOCUMENTS_DIR=$2
            shift 2
            ;;
        --jobs)
            (($# >= 2)) || { echo "verify-doom: --jobs requires a value" >&2; exit 2; }
            JOBS=$2
            shift 2
            ;;
        -h|--help) usage; exit 0 ;;
        *) echo "verify-doom: unknown option '$1'" >&2; usage >&2; exit 2 ;;
    esac
done

[[ -f "$SOURCE_ROOT/disk.img" ]] || {
    echo "verify-doom: missing $SOURCE_ROOT/disk.img; run ./build.sh build first" >&2
    exit 1
}
[[ -x "$SOURCE_ROOT/tools/sxfs-cli" ]] || {
    echo "verify-doom: missing sxfs-cli; run ./build.sh build first" >&2
    exit 1
}
command -v flock >/dev/null 2>&1 || {
    echo "verify-doom: flock was not found in PATH" >&2
    exit 1
}
exec 8>"$SOURCE_ROOT/disk.img.lock"
flock -n 8 || {
    echo "verify-doom: persistent image is busy" >&2
    exit 1
}

TEMP=$(mktemp -d "${TMPDIR:-/tmp}/savanxp-doom-persistence.XXXXXX")
cleanup() {
    local status=$?
    trap - EXIT
    rm -rf "$TEMP"
    exit "$status"
}
trap cleanup EXIT
mkdir -p "$TEMP/tools" "$TEMP/external" "$TEMP/ports/doomgeneric" "$TEMP/diskfs/lib"
cp "$SOURCE_ROOT/disk.img" "$TEMP/disk.img"
cp "$SOURCE_ROOT/tools/sxfs-cli" "$TEMP/tools/sxfs-cli"
chmod +x "$TEMP/tools/sxfs-cli"
# The port is built with the SDK, and make-sdk.sh packs every shared library
# listed in libraries.txt from the build's diskfs/lib. The isolated tree has
# not been built yet, so the libraries already built are copied; the base
# build replaces them with its own later anyway.
while read -r _ soname _; do
    [[ -f "$SOURCE_ROOT/diskfs/lib/$soname" ]] || {
        echo "verify-doom: missing $SOURCE_ROOT/diskfs/lib/$soname; run ./build.sh build first" >&2
        exit 1
    }
    cp "$SOURCE_ROOT/diskfs/lib/$soname" "$TEMP/diskfs/lib/$soname"
done < <(grep -v '^[[:space:]]*\(#\|$\)' "$ROOT/subsystems/posix/sdk/v1/runtime/libraries.txt")

if [[ -z "$WAD_PATH" ]]; then
    WAD_PATH="$TEMP/freedoom1.wad"
    printf 'SAVANXP-DOOM-PERSISTENCE-FIXTURE\n' > "$WAD_PATH"
elif [[ ! -f "$WAD_PATH" ]]; then
    echo "verify-doom: WAD does not exist: $WAD_PATH" >&2
    exit 1
else
    WAD_PATH=$(realpath "$WAD_PATH")
fi

export SAVANXP_OUTPUT_ROOT="$TEMP"
export SAVANXP_BUILD_DIR="$TEMP/linux"
export SAVANXP_DOOM_BUILD_ROOT="$TEMP/ports/doomgeneric"
export SAVANXP_EXTERNAL_ROOT="$TEMP/external"
export SAVANXP_DISK_IMAGE="$TEMP/disk.img"
export SAVANXP_SXFS_CLI="$TEMP/tools/sxfs-cli"

"$ROOT/ports/doomgeneric/build.sh" --wad "$WAD_PATH"

# Add data that the normal internal build must not replace.
DATA_STAGE="$TEMP/doom-data"
mkdir -p "$DATA_STAGE/games/doom/savegames"
printf 'default configuration\n' > "$DATA_STAGE/games/doom/default.cfg"
printf 'doom configuration\n' > "$DATA_STAGE/games/doom/doomgenericdoom.cfg"
printf 'savegame payload\n' > "$DATA_STAGE/games/doom/savegames/regression.sav"
mkdir -p "$DATA_STAGE/system/win/drive_c/program files/wordpad" "$DATA_STAGE/users/user/Settings" \
    "$DATA_STAGE/users/user/Documents"
WORDPAD_PATHS=("system/win/drive_c/program files/wordpad/wordpad.exe")
if [[ -n "$WORDPAD_DIR" ]]; then
    for name in wordpad.exe system32/mfc42u.dll system32/mfc42loc.dll; do
        [[ -f "$WORDPAD_DIR/$name" ]] || { echo "verify-doom: missing $WORDPAD_DIR/$name" >&2; exit 1; }
        cp "$WORDPAD_DIR/$name" "$DATA_STAGE/system/win/drive_c/program files/wordpad/$(basename -- "$name")"
    done
    WORDPAD_PATHS+=("system/win/drive_c/program files/wordpad/mfc42u.dll"
                    "system/win/drive_c/program files/wordpad/mfc42loc.dll")
else
    printf 'stand-in for the user'"'"'s wordpad.exe\n' > "$DATA_STAGE/system/win/drive_c/program files/wordpad/wordpad.exe"
fi
DOCUMENT_PATHS=(users/user/Settings/win32.reg users/user/Documents/Sesion.rtf)
if [[ -n "$DOCUMENTS_DIR" ]]; then
    for name in Sesion.rtf Sesion.txt win32.reg; do
        [[ -f "$DOCUMENTS_DIR/$name" ]] || { echo "verify-doom: missing $DOCUMENTS_DIR/$name" >&2; exit 1; }
    done
    cp "$DOCUMENTS_DIR/win32.reg" "$DATA_STAGE/users/user/Settings/win32.reg"
    cp "$DOCUMENTS_DIR/Sesion.rtf" "$DOCUMENTS_DIR/Sesion.txt" "$DATA_STAGE/users/user/Documents/"
    DOCUMENT_PATHS+=(users/user/Documents/Sesion.txt)
else
    printf 'SavanXP registry 1\n[software]\n[software\\Microsoft]\n' > "$DATA_STAGE/users/user/Settings/win32.reg"
    printf '{\\rtf1 Sesion}\n' > "$DATA_STAGE/users/user/Documents/Sesion.rtf"
fi
"$PYTHON" "$ROOT/tools/sxfs_sync.py" \
    --image "$TEMP/disk.img" \
    --source "$DATA_STAGE" \
    --cli "$TEMP/tools/sxfs-cli" \
    --sectors "${SAVANXP_SXFS_SECTORS:-2097152}"

DOOM_PATHS=(
    bin/doomgeneric
    "games/doom/$(basename -- "$WAD_PATH")"
    games/doom/default.cfg
    games/doom/doomgenericdoom.cfg
    games/doom/savegames/regression.sav
    "${WORDPAD_PATHS[@]}"
    "${DOCUMENT_PATHS[@]}"
)
"$TEMP/tools/sxfs-cli" extract "$TEMP/disk.img" "$TEMP/before" >/dev/null
(cd "$TEMP/before" && sha256sum -- "${DOOM_PATHS[@]}") > "$TEMP/doom.sha256"

"$ROOT/build.sh" build --jobs "$JOBS"
# The extractor leaves files already in its destination alone.
"$TEMP/tools/sxfs-cli" extract "$TEMP/disk.img" "$TEMP/after" >/dev/null
(cd "$TEMP/after" && sha256sum --check "$TEMP/doom.sha256")
echo "Doom and Windows program persistence: PASS"
