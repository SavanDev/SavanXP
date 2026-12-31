#!/usr/bin/env bash
# Linux build entry point. CMake owns the build graph; this script only
# resolves the preset-like options and prepares Linux-only external tools.
set -euo pipefail

# The physical path: reached through a symlink, the tree would get another
# spelling in every command, and Ninja would rebuild nearly all of it.
ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
BUILD_DIR=${SAVANXP_BUILD_DIR:-"$ROOT/build/linux"}
OUTPUT_ROOT=${SAVANXP_OUTPUT_ROOT:-"$ROOT/build"}
BUILD_TYPE=${SAVANXP_BUILD_TYPE:-Debug}
INCLUDE_TEST_APPS=${SAVANXP_INCLUDE_TEST_APPS:-ON}
ACCEL=${SAVANXP_ACCEL:-tcg}
SMP=${SAVANXP_SMP:-2}
VIRTIO=${SAVANXP_VIRTIO:-OFF}
GL=${SAVANXP_GL:-OFF}
USB=${SAVANXP_USB:-OFF}
IOMMU=${SAVANXP_IOMMU:-}
BOOT_OPTIONS=${SAVANXP_BOOT_OPTIONS:-}
HEADLESS=${SAVANXP_HEADLESS:-OFF}
JOBS=${SAVANXP_JOBS:-}
case "${SAVANXP_QUIET:-}" in
    1|ON|on|true|yes) QUIET=1 ;;
    *) QUIET=0 ;;
esac
QEMU_DISK_OPTION=()
QEMU_DISK_WRITE=0
PREPARE_DISK_OPTION=()
PREPARE_ERASE=()
MIGRATE_OPTIONS=()
PORT_NAME=""
PORT_ARGS=()
SMOKE_SCENARIO=""
SMOKE_TIMEOUT=120
SMOKE_TIMEOUT_SET=0
SMOKE_COMMAND_OVERRIDE=""
SMOKE_GPU_SOAK_ITERATIONS=${SAVANXP_GPU_SOAK_ITERATIONS:-}
SMOKE_LIST=0

COMMAND=build
if [[ $# -gt 0 && "$1" != -* ]]; then
    COMMAND=$1
    shift
fi
if [[ "$COMMAND" == smoke && $# -gt 0 && "$1" != -* ]]; then
    SMOKE_SCENARIO=$1
    shift
fi
if [[ "$COMMAND" == install-port && $# -gt 0 && "$1" != -* ]]; then
    PORT_NAME=$1
    shift
fi

while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-test-apps)
            INCLUDE_TEST_APPS=OFF
            shift
            ;;
        --debug)
            BUILD_TYPE=Debug
            shift
            ;;
        --release)
            BUILD_TYPE=RelWithDebInfo
            shift
            ;;
        --jobs)
            [[ $# -ge 2 ]] || { echo "build.sh: --jobs requires a value" >&2; exit 2; }
            JOBS=$2
            shift 2
            ;;
        --accel)
            [[ $# -ge 2 ]] || { echo "build.sh: --accel requires tcg or kvm" >&2; exit 2; }
            ACCEL=$2
            shift 2
            ;;
        --smp)
            [[ $# -ge 2 ]] || { echo "build.sh: --smp requires a value" >&2; exit 2; }
            SMP=$2
            shift 2
            ;;
        --virtio)
            VIRTIO=ON
            shift
            ;;
        --gl)
            GL=ON
            VIRTIO=ON
            shift
            ;;
        --usb)
            USB=ON
            shift
            ;;
        --headless)
            HEADLESS=ON
            shift
            ;;
        --disk-device|--disk-image)
            [[ $# -ge 2 ]] || { echo "build.sh: $1 requires a path" >&2; exit 2; }
            [[ ${#QEMU_DISK_OPTION[@]} -eq 0 ]] || {
                echo "build.sh: specify only one QEMU disk" >&2
                exit 2
            }
            QEMU_DISK_OPTION=("$1" "$2")
            shift 2
            ;;
        --disk-write)
            QEMU_DISK_WRITE=1
            shift
            ;;
        --output|--device|--image)
            [[ ( "$COMMAND" == prepare-disk && "$1" != --image ||
                 ( "$COMMAND" == update-disk || "$COMMAND" == install-port ) && "$1" != --output ) &&
               $# -ge 2 && ${#PREPARE_DISK_OPTION[@]} -eq 0 ]] || {
                echo "build.sh: prepare-disk takes one --output or --device path;" \
                     "update-disk and install-port take one --device or --image path" >&2
                exit 2
            }
            PREPARE_DISK_OPTION=("$1" "$2")
            shift 2
            ;;
        --)
            [[ "$COMMAND" == install-port ]] || { echo "build.sh: '--' requires install-port" >&2; exit 2; }
            shift
            PORT_ARGS=("$@")
            break
            ;;
        --erase)
            [[ "$COMMAND" == prepare-disk ]] || { echo "build.sh: --erase requires prepare-disk" >&2; exit 2; }
            PREPARE_ERASE=(--erase)
            shift
            ;;
        --iommu)
            [[ $# -ge 2 ]] || { echo "build.sh: --iommu requires none, amd or intel" >&2; exit 2; }
            IOMMU=$2
            shift 2
            ;;
        --boot-options)
            [[ $# -ge 2 ]] || { echo "build.sh: --boot-options requires a value" >&2; exit 2; }
            BOOT_OPTIONS=$2
            shift 2
            ;;
        --scenario)
            [[ $# -ge 2 ]] || { echo "build.sh: --scenario requires a value" >&2; exit 2; }
            SMOKE_SCENARIO=$2
            shift 2
            ;;
        --smoke-command)
            [[ $# -ge 2 ]] || { echo "build.sh: --smoke-command requires a value" >&2; exit 2; }
            SMOKE_COMMAND_OVERRIDE=$2
            shift 2
            ;;
        --timeout)
            [[ $# -ge 2 ]] || { echo "build.sh: --timeout requires a value" >&2; exit 2; }
            SMOKE_TIMEOUT=$2
            SMOKE_TIMEOUT_SET=1
            shift 2
            ;;
        --gpu-soak-iterations)
            [[ $# -ge 2 ]] || { echo "build.sh: --gpu-soak-iterations requires a value" >&2; exit 2; }
            SMOKE_GPU_SOAK_ITERATIONS=$2
            shift 2
            ;;
        --accept-findings)
            MIGRATE_OPTIONS+=(--accept-findings)
            shift
            ;;
        --list)
            SMOKE_LIST=1
            shift
            ;;
        --quiet)
            QUIET=1
            shift
            ;;
        --verbose)
            QUIET=0
            shift
            ;;
        -h|--help)
            cat <<'EOF'
Usage: ./build.sh [build|configure|kernel|userland|iso|run|debug|smoke|test|clean] [options]
       ./build.sh prepare-disk (--output IMAGE | --device DISK --erase) [options]
       ./build.sh update-disk (--image IMAGE | --device DISK) [options]
       ./build.sh install-port PORT [--image IMAGE | --device DISK] [-- PORT-OPTIONS]

Options:
  --no-test-apps   omit diagnostic and test applications
  (Catalog scenarios may also be used as direct commands, e.g. windowd-smoke.)
  --debug           configure a Debug build (default)
  --release         configure a RelWithDebInfo build
  --accel tcg|kvm   select the QEMU accelerator
  --smp N           set the number of virtual CPUs (default: 2)
  --virtio          use QEMU virtio hardware
  --gl              virtio hardware with virtio-vga-gl (virgl); needs virglrenderer
  --usb             add a QEMU xHCI controller with a USB keyboard and tablet
  --headless        do not open a graphical QEMU window
  --disk-image PATH   run/debug with an existing SxFS image file
  --disk-device PATH  run/debug with an existing SxFS block device, using a temporary overlay
  --disk-write        persist guest writes when using --disk-device
  --iommu none|amd|intel  add an emulated IOMMU (smokes: overrides the scenario's)
  --boot-options S  extra kernel boot options for the development image
  --jobs N          pass a parallelism limit to Ninja
  --scenario NAME   smoke scenario (for the smoke command)
  --smoke-command   override the scenario init command
  --timeout SEC     smoke timeout in seconds (default: 120)
  --gpu-soak-iterations N  iterations for the gpu-soak scenario
  --list            list smoke scenarios and exit
  --quiet           send build and test output to build/build-logs/ and print a
                    summary: errors, warnings, failed or skipped tests
                    (also SAVANXP_QUIET=1)
  --verbose         print the full output even when SAVANXP_QUIET is set
EOF
            exit 0
            ;;
        *)
            echo "build.sh: unknown option '$1'" >&2
            exit 2
            ;;
    esac
done
# The smoke runner and the port scripts read the same switch.
export SAVANXP_QUIET=$QUIET

# Keep the one-word smoke targets available on the native path too:
# `./build.sh windowd-smoke` is equivalent to `./build.sh smoke windowd-smoke`.
if [[ "$COMMAND" != smoke && -z "$SMOKE_SCENARIO" ]]; then
    if python3 "$ROOT/tools/smoke_catalog.py" "$COMMAND" --field command >/dev/null 2>&1; then
        SMOKE_SCENARIO="$COMMAND"
        COMMAND=smoke
    fi
fi

if ((SMOKE_LIST)); then
    [[ "$COMMAND" == smoke ]] || {
        echo "build.sh: --list is only valid with the smoke command" >&2
        exit 2
    }
    exec python3 "$ROOT/tools/smoke_catalog.py" --list
fi

case "$ACCEL" in
    tcg|kvm) ;;
    *)
        echo "build.sh: --accel must be tcg or kvm" >&2
        exit 2
        ;;
esac
[[ "$SMP" =~ ^[0-9]+$ ]] && ((SMP >= 1 && SMP <= 32)) || {
    echo "build.sh: --smp must be an integer between 1 and 32" >&2
    exit 2
}

SMOKE_SUCCESS="SMOKE PASS"
SMOKE_FAILURE="SMOKE FAIL"
SMOKE_PREPARE=""
SMOKE_REMOVE_PATHS=""
SMOKE_WIN32_FILES=""
SMOKE_QMP_CALLBACK=""
SMOKE_PORT_COMMAND=""
SMOKE_READY=""
SMOKE_QMP_DRIVER=""
SMOKE_AUDIO_DEVICE="auto"
SMOKE_WAV_NAME=""
SMOKE_WAV_CHECK=""
SMOKE_COMPLETION="serial"
SMOKE_READY_WAIT=0
SMOKE_HOST_SERVER=""
SMOKE_HOST_TEST=""
SMOKE_HOST_ACTION="taskbar"
SMOKE_VISUAL_SCENARIO=""
SMOKE_USB=False
SMOKE_USB_STICK_MIB=0
SMOKE_NO_PS2=False
SMOKE_NO_NETWORK=False
SMOKE_USB_NETWORK=False
SMOKE_NO_RNG=False
SMOKE_CAPTURE_FIXTURE=False
SMOKE_CLEAN_AUDIO_PREFERENCES=False
SMOKE_USB_POINTER=mouse
SMOKE_USB_HUB=False
SMOKE_USB_HOST=xhci
SMOKE_IOMMU=none
SMOKE_DISK_BUS=""
SMOKE_BOOT_OPTIONS=""
# Also read from the catalog, so --smoke-command (which skips it) needs them too.
SMOKE_UNSUPPORTED=""
SMOKE_REQUIRES_VIRTIO=False
SMOKE_NO_DISK=False
SMOKE_EXTRA_DISK_MIB=0
SMOKE_FAT_DISK_MIB=0
SMOKE_SXFS3_DISK_MIB=0
if [[ "$COMMAND" == smoke ]]; then
    [[ -n "$SMOKE_SCENARIO" ]] || SMOKE_SCENARIO=smoke
    if [[ -n "$SMOKE_COMMAND_OVERRIDE" ]]; then
        SMOKE_SPEC=$SMOKE_COMMAND_OVERRIDE
    else
        SMOKE_SPEC=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field command)
        SMOKE_SUCCESS=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field success)
        SMOKE_FAILURE=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field failure)
        if ((SMOKE_TIMEOUT_SET == 0)); then
            SMOKE_TIMEOUT=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field timeout)
        fi
        SMOKE_PREPARE=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field prepare)
        SMOKE_REMOVE_PATHS=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field remove_paths)
        SMOKE_QMP_CALLBACK=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field qmp_callback)
        SMOKE_PORT_COMMAND=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field port_command)
        SMOKE_READY=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field ready)
        SMOKE_QMP_DRIVER=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field qmp_driver)
        SMOKE_AUDIO_DEVICE=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field audio_device)
        SMOKE_WAV_NAME=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field wav_name)
        SMOKE_WAV_CHECK=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field wav_check)
        SMOKE_COMPLETION=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field completion)
        SMOKE_READY_WAIT=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field ready_wait)
        SMOKE_HOST_SERVER=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field host_server)
        SMOKE_HOST_TEST=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field host_test)
        SMOKE_UNSUPPORTED=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field unsupported)
        SMOKE_HOST_ACTION=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field host_action)
        SMOKE_VISUAL_SCENARIO=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field visual_scenario)
        SMOKE_REQUIRES_VIRTIO=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field requires_virtio)
        SMOKE_CAPTURE_FIXTURE=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field capture_fixture)
        SMOKE_CLEAN_AUDIO_PREFERENCES=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field clean_audio_preferences)
        SMOKE_USB_NETWORK=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field usb_network)
        SMOKE_USB_SERIAL=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field usb_serial)
        SMOKE_NO_NETWORK=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field no_network)
        SMOKE_NO_RNG=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field no_rng)
        SMOKE_NO_DISK=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field no_disk)
        SMOKE_EXTRA_DISK_MIB=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field extra_disk_mib)
        SMOKE_SECOND_AHCI=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field second_ahci)
        SMOKE_DISK_BUS=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field disk_bus)
        SMOKE_FAT_DISK_MIB=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field fat_disk_mib)
        SMOKE_SXFS3_DISK_MIB=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field sxfs3_disk_mib)
        SMOKE_USB=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field usb)
        SMOKE_USB_STICK_MIB=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field usb_stick_mib)
        SMOKE_NO_PS2=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field no_ps2)
        SMOKE_USB_POINTER=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field usb_pointer)
        SMOKE_USB_HUB=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field usb_hub)
        SMOKE_USB_HOST=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field usb_host)
        SMOKE_IOMMU=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field iommu)
        SMOKE_BOOT_OPTIONS=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field boot_options)
        SMOKE_WIN32_FILES=$(python3 "$ROOT/tools/smoke_catalog.py" "$SMOKE_SCENARIO" --field win32_files)
        [[ -z "$SMOKE_UNSUPPORTED" ]] || {
            echo "build.sh: smoke scenario '$SMOKE_SCENARIO' is not Linux-ready: $SMOKE_UNSUPPORTED" >&2
            exit 1
        }
        [[ -z "$SMOKE_HOST_TEST" ]] || SMOKE_SPEC=""
        if [[ "$SMOKE_SCENARIO" == gpu-soak && -n "$SMOKE_GPU_SOAK_ITERATIONS" ]]; then
            [[ "$SMOKE_GPU_SOAK_ITERATIONS" =~ ^[1-9][0-9]*$ ]] || {
                echo "build.sh: --gpu-soak-iterations must be a positive integer" >&2
                exit 2
            }
            SMOKE_SPEC="gputest --soak $SMOKE_GPU_SOAK_ITERATIONS"
            if ((SMOKE_TIMEOUT_SET == 0)); then
                SMOKE_TIMEOUT=$(( (SMOKE_GPU_SOAK_ITERATIONS + 15) / 16 * 60 ))
                ((SMOKE_TIMEOUT >= 360)) || SMOKE_TIMEOUT=360
            fi
        fi
    fi
    if [[ -n "$SMOKE_GPU_SOAK_ITERATIONS" && "$SMOKE_SCENARIO" != gpu-soak ]]; then
        echo "build.sh: --gpu-soak-iterations is only valid for gpu-soak" >&2
        exit 2
    fi
    INCLUDE_TEST_APPS=ON
    HEADLESS=ON
    [[ "$SMOKE_TIMEOUT" =~ ^[0-9]+([.][0-9]+)?$ ]] || {
        echo "build.sh: smoke timeout must be a positive number" >&2
        exit 2
    }
elif [[ -n "$SMOKE_SCENARIO" || -n "$SMOKE_COMMAND_OVERRIDE" ]]; then
    echo "build.sh: --scenario/--smoke-command require the smoke command" >&2
    exit 2
fi
if [[ "$COMMAND" != smoke && -n "$SMOKE_GPU_SOAK_ITERATIONS" ]]; then
    echo "build.sh: --gpu-soak-iterations requires the gpu-soak smoke" >&2
    exit 2
fi

case "$COMMAND" in
    build|configure|kernel|userland|iso|prepare-disk|update-disk|install-port|migrate-disk|rollback-disk|run|debug|smoke|test|clean) ;;
    *)
        echo "build.sh: unknown command '$COMMAND'" >&2
        exit 2
        ;;
esac

if [[ "$COMMAND" == prepare-disk ]]; then
    if [[ ${#PREPARE_DISK_OPTION[@]} -eq 0 ||
          "${PREPARE_DISK_OPTION[0]}" == --device && ${#PREPARE_ERASE[@]} -eq 0 ||
          "${PREPARE_DISK_OPTION[0]}" == --output && ${#PREPARE_ERASE[@]} -ne 0 ]]; then
        echo "build.sh: use prepare-disk --output IMAGE or --device DISK --erase" >&2
        exit 2
    fi
fi
if [[ "$COMMAND" == update-disk && ${#PREPARE_DISK_OPTION[@]} -eq 0 ]]; then
    echo "build.sh: use update-disk --image IMAGE or --device DISK" >&2
    exit 2
fi
if [[ "$COMMAND" == install-port ]]; then
    if [[ ! "$PORT_NAME" =~ ^[A-Za-z0-9_-]+$ || ! -f "$ROOT/ports/$PORT_NAME/build.sh" ]]; then
        echo "build.sh: use install-port PORT, where PORT is one of:" \
             "$(cd "$ROOT/ports" && ls -d -- */build.sh 2>/dev/null | sed 's#/build.sh##' | tr '\n' ' ')" >&2
        exit 2
    fi
fi

if [[ "$COMMAND" != run && "$COMMAND" != debug ]] &&
    (( ${#QEMU_DISK_OPTION[@]} || QEMU_DISK_WRITE )); then
    echo "build.sh: QEMU disk options require run or debug" >&2
    exit 2
fi
if (( QEMU_DISK_WRITE )) && [[ "${QEMU_DISK_OPTION[0]:-}" != --disk-device ]]; then
    echo "build.sh: --disk-write requires --disk-device" >&2
    exit 2
fi

# Some ports own a multi-phase host smoke (build/install + more than one QEMU
# boot).  The catalog only names the port entry point; the port keeps the
# workflow and its cleanup rules next to the code it tests.
if [[ "$COMMAND" == smoke && -n "$SMOKE_PORT_COMMAND" && -z "$SMOKE_COMMAND_OVERRIDE" ]]; then
    export SAVANXP_OUTPUT_ROOT="$OUTPUT_ROOT"
    export SAVANXP_BUILD_DIR="$BUILD_DIR"
    export SAVANXP_ACCEL="$ACCEL"
    export SAVANXP_SMP="$SMP"
    export SAVANXP_VIRTIO="$VIRTIO"
    export SAVANXP_HEADLESS="$HEADLESS"
    ((SMOKE_TIMEOUT_SET == 0)) || export SAVANXP_SMOKE_TIMEOUT="$SMOKE_TIMEOUT"
    [[ -z "$JOBS" ]] || export SAVANXP_JOBS="$JOBS"
    (cd "$ROOT" && bash -c "$SMOKE_PORT_COMMAND")
    exit $?
fi

require_tool() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "build.sh: required tool '$1' was not found in PATH" >&2
        exit 1
    }
}

for tool in cmake ninja ctest clang clang++ ld.lld lld-link llvm-rc llvm-objcopy llvm-readelf llvm-ar python3 git flock; do
    require_tool "$tool"
done

if [[ "$COMMAND" == smoke ]]; then
    require_tool flock
    mkdir -p "$OUTPUT_ROOT"
    exec 9>"$OUTPUT_ROOT/smoke-runner.lock"
    flock -n 9 || {
        echo "build.sh: another smoke scenario is already running" >&2
        exit 1
    }
fi

if ! python3 -c 'import PIL' >/dev/null 2>&1; then
    echo "build.sh: Python Pillow is required (python3 -m pip install Pillow)" >&2
    exit 1
fi

LIMINE_ROOT="$ROOT/tools/limine"
if [[ ! -f "$LIMINE_ROOT/BOOTX64.EFI" ]]; then
    echo "==> Fetching Limine"
    rm -rf "$LIMINE_ROOT"
    git clone --depth 1 --branch v10.x-binary \
        https://github.com/limine-bootloader/limine.git "$LIMINE_ROOT"
fi

# The ISO deployer is built from the checked-out Limine source when needed.
if [[ "$COMMAND" == iso && ! -x "$LIMINE_ROOT/limine" ]]; then
    require_tool make
    echo "==> Building the Limine ISO deployer"
    make -C "$LIMINE_ROOT"
fi

SMOKE_SERVER_PID=""
SMOKE_SERVER_PORT_FILE=""
cleanup_smoke_server() {
    if [[ -n "$SMOKE_SERVER_PID" ]] && kill -0 "$SMOKE_SERVER_PID" 2>/dev/null; then
        kill "$SMOKE_SERVER_PID" 2>/dev/null || true
        wait "$SMOKE_SERVER_PID" 2>/dev/null || true
    fi
    [[ -z "$SMOKE_SERVER_PORT_FILE" ]] || rm -f "$SMOKE_SERVER_PORT_FILE"
}
if [[ "$COMMAND" == smoke && -n "$SMOKE_HOST_SERVER" ]]; then
    SMOKE_SERVER_SCRIPT=""
    SMOKE_SERVER_TAG=""
    if [[ "$SMOKE_HOST_SERVER" == tcp ]]; then
        SMOKE_SERVER_SCRIPT="$ROOT/tools/tcp_echo_server.py"
        SMOKE_SERVER_TAG="tcp"
    elif [[ "$SMOKE_HOST_SERVER" == ntp ]]; then
        SMOKE_SERVER_SCRIPT="$ROOT/tools/ntp_server.py"
        SMOKE_SERVER_TAG="ntp"
    else
        echo "build.sh: unknown host server '$SMOKE_HOST_SERVER'" >&2
        exit 1
    fi
    mkdir -p "$OUTPUT_ROOT/smoke-logs"
    SMOKE_SERVER_PORT_FILE="$OUTPUT_ROOT/smoke-logs/${SMOKE_SERVER_TAG}-smoke.port"
    rm -f "$SMOKE_SERVER_PORT_FILE"
    python3 "$SMOKE_SERVER_SCRIPT" \
        --port 0 \
        --port-file "$SMOKE_SERVER_PORT_FILE" \
        >"$OUTPUT_ROOT/smoke-logs/${SMOKE_SERVER_TAG}-smoke.server.log" 2>&1 &
    SMOKE_SERVER_PID=$!
    trap cleanup_smoke_server EXIT
    for _ in {1..100}; do
        [[ -s "$SMOKE_SERVER_PORT_FILE" ]] && break
        kill -0 "$SMOKE_SERVER_PID" 2>/dev/null || {
            cat "$OUTPUT_ROOT/smoke-logs/${SMOKE_SERVER_TAG}-smoke.server.log" >&2
            exit 1
        }
        sleep 0.1
    done
    [[ -s "$SMOKE_SERVER_PORT_FILE" ]] || {
        echo "build.sh: host server did not publish a port" >&2
        exit 1
    }
    SMOKE_SERVER_PORT=$(<"$SMOKE_SERVER_PORT_FILE")
    SMOKE_SPEC=${SMOKE_SPEC//\{port\}/$SMOKE_SERVER_PORT}
fi

CONFIGURE_ARGS=(
    -S "$ROOT"
    -B "$BUILD_DIR"
    -G Ninja
    "-DCMAKE_BUILD_TYPE=$BUILD_TYPE"
    "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"
    "-DSAVANXP_OUTPUT_ROOT=$OUTPUT_ROOT"
    "-DSAVANXP_INCLUDE_TEST_APPS=$INCLUDE_TEST_APPS"
    "-DSAVANXP_ACCEL=$ACCEL"
    "-DSAVANXP_SMP=$SMP"
    "-DSAVANXP_VIRTIO=$VIRTIO"
    "-DSAVANXP_HEADLESS=$HEADLESS"
    "-DSAVANXP_SMOKE_COMMAND=${SMOKE_SPEC:-}"
    "-DSAVANXP_BOOT_OPTIONS=${SMOKE_BOOT_OPTIONS:+$SMOKE_BOOT_OPTIONS }${BOOT_OPTIONS}"
)
if [[ ! -f "$BUILD_DIR/CMakeCache.txt" ]]; then
    CONFIGURE_ARGS+=("-DCMAKE_TOOLCHAIN_FILE=$ROOT/cmake/toolchain-linux.cmake")
fi

# Quiet mode: a step's full output goes to build-logs/<log> and the console
# gets one summary line, plus the warnings, errors or failed tests needed to
# act on it. The step's exit status is kept. See docs/build/BUILD_CMAKE.md.
LOG_DIR="$OUTPUT_ROOT/build-logs"
run_step() {
    local kind=$1 label=$2 log="$LOG_DIR/$3"
    shift 3
    if ((QUIET == 0)); then
        "$@"
        return
    fi
    mkdir -p "$LOG_DIR"
    local start=$SECONDS status=0
    "$@" >"$log" 2>&1 || status=$?
    python3 "$ROOT/tools/build_log_summary.py" --kind "$kind" --label "$label" \
        --status "$status" --seconds "$((SECONDS - start))" \
        --root "$ROOT" --build-dir "$BUILD_DIR" "$log"
    return "$status"
}

configure() {
    ((QUIET)) || echo "==> Configuring $BUILD_DIR ($BUILD_TYPE)"
    run_step configure "configure ($BUILD_TYPE)" configure.log cmake "${CONFIGURE_ARGS[@]}"
}

build_target() {
    local target=$1
    shift
    local args=(--build "$BUILD_DIR" --target "$target")
    [[ -z "$JOBS" ]] || args+=(--parallel "$JOBS")
    # Quiet mode keeps Ninja's reason for every step in the log, so the summary
    # can say why a build ran far more steps than a commit costs.
    ((QUIET == 0)) || set -- "$@" -- -d explain
    run_step ninja "build $target" "build-$target.log" cmake "${args[@]}" "$@"
}

run_ctest() {
    local label=$1 log=$2
    shift 2
    local ctest_jobs=${JOBS:-$(nproc 2>/dev/null || echo 4)}
    run_step ctest "$label" "$log" ctest --test-dir "$BUILD_DIR" --output-on-failure --parallel "$ctest_jobs" "$@"
}

case "$COMMAND" in
    configure)
        configure
        ;;
    build)
        configure
        build_target savanxp
        # Que ningun ejecutable lleve copia propia de una libreria que mapea. No
        # hay fallo visible si lo hace: el programa corre y todo test pasa, solo
        # no se comparte nada. Ver tools/check_shared_libs.py.
        python3 "$ROOT/tools/check_shared_libs.py" "$BUILD_DIR"
        ;;
    kernel)
        configure
        build_target savanxp_kernel
        ;;
    userland)
        configure
        build_target savanxp_userland
        ;;
    iso)
        configure
        build_target savanxp_iso
        ;;
    prepare-disk)
        configure
        build_target savanxp_install_files
        exec python3 "$ROOT/tools/prepare_disk.py" "${PREPARE_DISK_OPTION[@]}" "${PREPARE_ERASE[@]}" \
            --boot "$OUTPUT_ROOT/image" --diskfs "$OUTPUT_ROOT/diskfs" --tools "$OUTPUT_ROOT/tools" \
            --config "$ROOT/boot/limine-installed.conf" --sync "$ROOT/tools/sxfs_sync.py" \
            --python "$(command -v python3)" --sudo "$(<"$OUTPUT_ROOT/tools/sudo.path")"
        ;;
    update-disk)
        configure
        build_target savanxp_install_files
        exec python3 "$ROOT/tools/update_disk.py" "${PREPARE_DISK_OPTION[@]}" \
            --boot "$OUTPUT_ROOT/image" --diskfs "$OUTPUT_ROOT/diskfs" --tools "$OUTPUT_ROOT/tools" \
            --config "$ROOT/boot/limine-installed.conf" --sudo "$(<"$OUTPUT_ROOT/tools/sudo.path")"
        ;;
    install-port)
        # The port's own installer does the work; this only names its target.
        # A whole disk or image made by prepare-disk is accepted like update-disk
        # takes it: tools/sxfs_sync.py finds the SxFS root in its partition table.
        if ((${#PREPARE_DISK_OPTION[@]})); then
            target=${PREPARE_DISK_OPTION[1]}
            [[ "$target" == /* ]] || target="$PWD/$target"
            [[ -e "$target" ]] || { echo "build.sh: install-port target does not exist: $target" >&2; exit 1; }
            if [[ "${PREPARE_DISK_OPTION[0]}" == --device && ! -b "$target" ]]; then
                echo "build.sh: --device requires a block device: $target" >&2
                exit 1
            fi
            if [[ "${PREPARE_DISK_OPTION[0]}" == --image && ! -f "$target" ]]; then
                echo "build.sh: --image requires a regular file: $target" >&2
                exit 1
            fi
            export SAVANXP_DISK_IMAGE="$target"
        fi
        exec bash "$ROOT/ports/$PORT_NAME/build.sh" "${PORT_ARGS[@]}"
        ;;
    smoke)
        if [[ -n "$SMOKE_HOST_TEST" ]]; then
            configure
            build_target savanxp_tests
            run_ctest "ctest $SMOKE_HOST_TEST" "ctest-$SMOKE_HOST_TEST.log" -R "^${SMOKE_HOST_TEST}$"
            exit $?
        fi
        configure
        build_target savanxp_disk
        if [[ -n "$SMOKE_PREPARE" ]]; then
            export SAVANXP_OUTPUT_ROOT="$OUTPUT_ROOT"
            export SAVANXP_DISK_IMAGE="$OUTPUT_ROOT/disk.img"
            export SAVANXP_SXFS_CLI="$OUTPUT_ROOT/tools/sxfs-cli"
            while IFS= read -r prepare_command; do
                [[ -n "$prepare_command" ]] || continue
                echo "==> Preparing smoke scenario: $prepare_command"
                (cd "$ROOT" && bash -c "$prepare_command")
            done <<< "$SMOKE_PREPARE"
        fi
        build_target savanxp_image
        if [[ -n "$SMOKE_SPEC" ]]; then
            [[ -f "$OUTPUT_ROOT/rootfs/SMOKE" ]] && \
                [[ "$(<"$OUTPUT_ROOT/rootfs/SMOKE")" == "$SMOKE_SPEC" ]] || {
                echo "build.sh: staged smoke specification does not match the catalog" >&2
                exit 1
            }
        else
            [[ ! -e "$OUTPUT_ROOT/rootfs/SMOKE" ]] || {
                echo "build.sh: stale smoke specification remains in rootfs" >&2
                exit 1
            }
        fi
        SMOKE_ARGS=(
            --scenario "$SMOKE_SCENARIO"
            --command "$SMOKE_SPEC"
            --ready-token "$SMOKE_READY"
            --qmp-driver "$SMOKE_QMP_DRIVER"
            --completion "$SMOKE_COMPLETION"
            --host-action "$SMOKE_HOST_ACTION"
            --visual-scenario "$SMOKE_VISUAL_SCENARIO"
            --ready-wait "$SMOKE_READY_WAIT"
            --audio-device "$SMOKE_AUDIO_DEVICE"
            --image-root "$OUTPUT_ROOT/image"
            --disk-image "$OUTPUT_ROOT/disk.img"
            --sxfs-cli "$OUTPUT_ROOT/tools/sxfs-cli"
            --success-token "$SMOKE_SUCCESS"
            --failure-token "$SMOKE_FAILURE"
            --timeout "$SMOKE_TIMEOUT"
            --accel "$ACCEL"
            --smp "$SMP"
        )
        [[ "$VIRTIO" == ON ]] && SMOKE_ARGS+=(--virtio)
        [[ "$GL" == ON ]] && SMOKE_ARGS+=(--gl)
        # Un escenario que necesita un device paravirtualizado no puede correr
        # en la maquina base: sin --virtio no hay tablet y el fallo seria del
        # escenario, no del arbol. Decirlo aqui evita ese falso positivo.
        [[ "$SMOKE_REQUIRES_VIRTIO" == True ]] && SMOKE_ARGS+=(--requires-virtio)
        [[ "$SMOKE_CAPTURE_FIXTURE" == True ]] && SMOKE_ARGS+=(--capture-fixture)
        [[ "$SMOKE_CLEAN_AUDIO_PREFERENCES" == True ]] && SMOKE_ARGS+=(--clean-audio-preferences)
        [[ "$SMOKE_USB_NETWORK" == True ]] && SMOKE_ARGS+=(--usb-network)
        [[ "$SMOKE_USB_SERIAL" == True ]] && SMOKE_ARGS+=(--usb-serial)
        [[ "$SMOKE_NO_NETWORK" == True ]] && SMOKE_ARGS+=(--no-network)
        [[ "$SMOKE_NO_RNG" == True ]] && SMOKE_ARGS+=(--no-rng)
        [[ "$SMOKE_NO_DISK" == True ]] && SMOKE_ARGS+=(--no-disk)
        [[ "$SMOKE_EXTRA_DISK_MIB" == 0 ]] || SMOKE_ARGS+=(--extra-disk-mib "$SMOKE_EXTRA_DISK_MIB")
        [[ "$SMOKE_SECOND_AHCI" == True ]] && SMOKE_ARGS+=(--second-ahci)
        [[ -z "$SMOKE_DISK_BUS" ]] || SMOKE_ARGS+=(--disk-bus "$SMOKE_DISK_BUS")
        if [[ "$SMOKE_FAT_DISK_MIB" != 0 ]]; then
            build_target savanxp_fat_image
            SMOKE_ARGS+=(--fat-disk-mib "$SMOKE_FAT_DISK_MIB" --fat-image "$OUTPUT_ROOT/tools/fat-image")
        fi
        [[ "$SMOKE_SXFS3_DISK_MIB" == 0 ]] || SMOKE_ARGS+=(--sxfs3-disk-mib "$SMOKE_SXFS3_DISK_MIB")
        [[ "$SMOKE_USB" == True || "$USB" == ON ]] && SMOKE_ARGS+=(--usb --usb-pointer "$SMOKE_USB_POINTER")
        [[ "$SMOKE_NO_PS2" == True ]] && SMOKE_ARGS+=(--no-ps2)
        [[ "$SMOKE_USB_HUB" == True ]] && SMOKE_ARGS+=(--usb-hub)
        SMOKE_ARGS+=(--usb-host "$SMOKE_USB_HOST")
        SMOKE_ARGS+=(--iommu "${IOMMU:-$SMOKE_IOMMU}")
        if [[ "$SMOKE_USB_STICK_MIB" != 0 ]]; then
            build_target savanxp_fat_image
            SMOKE_ARGS+=(--usb-stick-mib "$SMOKE_USB_STICK_MIB" --fat-image "$OUTPUT_ROOT/tools/fat-image")
        fi
        [[ -z "$SMOKE_WAV_NAME" ]] || SMOKE_ARGS+=(--wav-path "$OUTPUT_ROOT/$SMOKE_WAV_NAME")
        [[ -z "$SMOKE_WAV_CHECK" ]] || SMOKE_ARGS+=(--wav-check "$SMOKE_WAV_CHECK")
        if [[ -n "$SMOKE_QMP_CALLBACK" ]]; then
            if [[ "$SMOKE_QMP_CALLBACK" = /* ]]; then
                SMOKE_ARGS+=(--qmp-callback "$SMOKE_QMP_CALLBACK")
            else
                SMOKE_ARGS+=(--qmp-callback "$ROOT/$SMOKE_QMP_CALLBACK")
            fi
        fi
        if [[ -n "$SMOKE_REMOVE_PATHS" ]]; then
            while IFS= read -r remove_path; do
                [[ -n "$remove_path" ]] || continue
                SMOKE_ARGS+=(--remove-path "$remove_path")
            done <<< "$SMOKE_REMOVE_PATHS"
        fi
        if [[ -n "$SMOKE_WIN32_FILES" ]]; then
            while IFS= read -r win32_file; do
                [[ -n "$win32_file" ]] || continue
                SMOKE_ARGS+=(--win32-file "$win32_file")
            done <<< "$SMOKE_WIN32_FILES"
        fi
        if python3 "$ROOT/tools/run_smoke.py" "${SMOKE_ARGS[@]}"; then
            smoke_status=0
        else
            smoke_status=$?
        fi
        cleanup_smoke_server
        trap - EXIT
        exit "$smoke_status"
        ;;
    run|debug)
        configure
        if (( ${#QEMU_DISK_OPTION[@]} )); then
            build_target savanxp_image
        else
            build_target savanxp
            QEMU_DISK_OPTION=(--disk-image "$OUTPUT_ROOT/disk.img")
        fi
        QEMU_ARGS=(
            --image-root "$OUTPUT_ROOT/image"
            "${QEMU_DISK_OPTION[@]}"
            --accel "$ACCEL"
            --smp "$SMP"
        )
        (( QEMU_DISK_WRITE == 0 )) || QEMU_ARGS+=(--disk-write)
        [[ "$VIRTIO" == ON ]] && QEMU_ARGS+=(--virtio)
        [[ "$GL" == ON ]] && QEMU_ARGS+=(--gl)
        [[ "$USB" == ON ]] && QEMU_ARGS+=(--usb)
        [[ "$HEADLESS" == ON ]] && QEMU_ARGS+=(--headless)
        [[ -z "$IOMMU" ]] || QEMU_ARGS+=(--iommu "$IOMMU")
        [[ "$COMMAND" == debug ]] && QEMU_ARGS+=(--debug)
        exec python3 "$ROOT/tools/run_qemu.py" "${QEMU_ARGS[@]}"
        ;;
    test)
        configure
        build_target savanxp_tests
        run_ctest ctest ctest.log
        ;;
    migrate-disk)
        # Explicit only: build never changes an existing image's format
        # (docs/fs/SXFS_MIGRATION.md). The v2 original stays as
        # disk.img.v2-backup for rollback-disk.
        configure
        build_target savanxp_sxfs_cli
        exec python3 "$ROOT/tools/migrate_disk.py" --image "$OUTPUT_ROOT/disk.img" \
            --cli "$OUTPUT_ROOT/tools/sxfs-cli" "${MIGRATE_OPTIONS[@]}"
        ;;
    rollback-disk)
        exec python3 "$ROOT/tools/migrate_disk.py" --image "$OUTPUT_ROOT/disk.img" \
            --cli "$OUTPUT_ROOT/tools/sxfs-cli" --rollback
        ;;
    clean)
        # CMake removes generated outputs it owns, but the persistent image is
        # deliberately not a cleanable output and external/ stays untouched.
        build_target clean
        ;;
esac
