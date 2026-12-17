#!/usr/bin/env bash
# L0 of the Linux subsystem (SSLX): rebuild the pinned profile and its
# reference outputs on a Linux build host.
#
#   profile.sh setup      fetch the pinned Alpine root and packages, by hash
#   profile.sh setup-xterm  prepare a separate pinned Alpine xterm test root
#   profile.sh setup-wget-https  prepare xterm plus the pinned GNU Wget TLS client
#   profile.sh setup-python  prepare xterm plus pinned Python 3.14 and its stdlib
#   profile.sh setup-ytdlp   prepare xterm, the pinned Python and yt-dlp
#   profile.sh fixtures   build the fixtures and print their hashes
#   profile.sh trace      run every fixture and Xeyes under strace, with the
#                         X requests recorded, into build/linux-profile/out
#   profile.sh all        the three in order
#
# The general profile runs in an unprivileged user namespace (bwrap):
# no root, no package installed on the host. Nothing it fetches is
# committed. setup-xterm extracts only the pinned regular files, without
# running APK scripts; see docs/userland/LINUX_XTERM_PROFILE.md.
#
# Host tools: bash, bwrap, curl, sha256sum, tar, clang, ld.lld, python3, and
# ImageMagick (magick) for the screenshots.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../.." && pwd)"
profile=linux-profile
locks=("$here/alpine.lock")
xterm_args=()
work="${SSLX_PROFILE_DIR:-$repo/build/$profile}"
if [[ ${1:-} == setup-xterm ]]; then
    profile=linux-xterm-profile
    locks=("$here/xterm.lock")
    work="${SSLX_XTERM_PROFILE_DIR:-$repo/build/$profile}"
elif [[ ${1:-} == setup-wget-https ]]; then
    profile=linux-wget-https-profile
    locks=("$here/xterm.lock" "$here/wget-https.lock")
    xterm_args=(--https)
    work="${SSLX_WGET_HTTPS_PROFILE_DIR:-$repo/build/$profile}"
elif [[ ${1:-} == setup-python ]]; then
    profile=linux-python-profile
    locks=("$here/xterm.lock" "$here/python.lock")
    xterm_args=(--python)
    work="${SSLX_PYTHON_PROFILE_DIR:-$repo/build/$profile}"
elif [[ ${1:-} == setup-ytdlp ]]; then
    profile=linux-ytdlp-profile
    locks=("$here/xterm.lock" "$here/python.lock" "$here/ytdlp.lock")
    xterm_args=(--ytdlp)
    work="${SSLX_YTDLP_PROFILE_DIR:-$repo/build/$profile}"
fi
root="$work/root"
out="$work/out"
pkgs="$work/packages"
xsock="$work/xsock"
fixsrc="$repo/subsystems/linux/fixtures"

mirror="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"
branch="v3.24"
rootfs="alpine-minirootfs-3.24.4-x86_64.tar.gz"
rootfs_sha256="cdaa38cb8de3537967ee5b6c9b6cd00cc962da2b018e6eea48696bb274923012"

need() {
    for t in "$@"; do
        command -v "$t" >/dev/null || { echo "profile.sh: '$t' not found on PATH" >&2; exit 1; }
    done
}

# Run a command inside the Alpine root. The X socket directory is shared
# with the host, where the recording proxy runs.
guest() {
    mkdir -p "$xsock" "$out"
    local caps=(--cap-add CAP_SYS_CHROOT)
    if [[ ${SSLX_PROFILE_DAC:-0} == 1 ]]; then caps+=(--cap-add CAP_DAC_OVERRIDE); fi
    bwrap --bind "$root" / --proc /proc --dev /dev --tmpfs /tmp \
        --bind "$xsock" /tmp/.X11-unix --bind "$out" /out \
        --unshare-user --uid "${SSLX_PROFILE_UID:-0}" --gid "${SSLX_PROFILE_UID:-0}" --unshare-net --unshare-uts --hostname savanxp \
        "${caps[@]}" \
        --clearenv --setenv PATH /usr/sbin:/usr/bin:/sbin:/bin --setenv HOME /root \
        "$@"
}

cmd_setup() {
    need curl sha256sum tar
    if [[ $profile != linux-profile ]]; then need python3; else need bwrap; fi
    mkdir -p "$work" "$pkgs"
    if [ ! -f "$work/$rootfs" ]; then
        curl -fsSL -o "$work/$rootfs.part" "$mirror/$branch/releases/x86_64/$rootfs"
        mv "$work/$rootfs.part" "$work/$rootfs"
    fi
    echo "$rootfs_sha256  $work/$rootfs" | sha256sum -c --quiet
    # Start from an empty root, so files a previous setup left there cannot
    # survive into the staged runtime.
    rm -rf "$root"
    mkdir -p "$root"
    if [[ $profile == linux-profile ]]; then
        tar -xzf "$work/$rootfs" -C "$root"
    fi

    # Every package of the closure, fetched by name and version and checked
    # against the lock before reading them. The general profile also passes
    # them through apk; xterm copies only the manifest files and runs no scripts.
    local list=() archives=()
    while read -r name version package_repo sha; do
        case "$name" in ''|'#'*) continue ;; esac
        local file="$name-$version.apk"
        if [ ! -f "$pkgs/$file" ]; then
            curl -fsSL -o "$pkgs/$file.part" "$mirror/$branch/$package_repo/x86_64/$file"
            mv "$pkgs/$file.part" "$pkgs/$file"
        fi
        echo "$sha  $pkgs/$file" | sha256sum -c --quiet
        list+=("/packages/$file")
        archives+=("$pkgs/$file")
    done < <(cat "${locks[@]}")
    if [[ $profile != linux-profile ]]; then
        python3 "$repo/tools/linux_xterm_profile.py" --root "$root" "${xterm_args[@]}" --archives "$work/$rootfs" "${archives[@]}"
        echo "profile.sh: $profile test files ready at $root"
        return
    fi
    bwrap --bind "$root" / --ro-bind "$pkgs" /packages --proc /proc --dev /dev \
        --tmpfs /tmp --unshare-user --uid 0 --gid 0 --unshare-net \
        --clearenv --setenv PATH /usr/sbin:/usr/bin:/sbin:/bin \
        apk add --no-network --quiet --repositories-file /dev/null "${list[@]}"
    echo "profile.sh: root ready at $root"
}

# Static C fixtures: the project's clang and lld against the pinned musl-dev
# files, and nothing from the host's C library or compiler runtime.
musl_static() {
    local src="$1" dst="$2"
    clang --target=x86_64-linux-musl -nostdinc -isystem "$root/usr/include" \
        -isystem "$(clang -print-resource-dir)/include" \
        -static -nostdlib -fuse-ld=lld -O2 -Wall -s -Wl,--build-id=none \
        -o "$dst" "$root/usr/lib/crt1.o" "$root/usr/lib/crti.o" "$src" \
        "$root/usr/lib/libc.a" "$root/usr/lib/crtn.o"
}

cmd_fixtures() {
    need clang ld.lld python3
    local f="$root/fixtures"
    mkdir -p "$f"
    # The libc-free fixtures name their target, so the build (Linux.cmake)
    # makes the same bytes whatever its compiler defaults to.
    local target=--target=x86_64-pc-linux-gnu
    clang $target -nostdlib -static -fuse-ld=lld -Wl,--build-id=none \
        -o "$f/hello" "$fixsrc/hello/hello.S"
    clang $target -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -O1 \
        -fuse-ld=lld -s -Wl,--build-id=none \
        -o "$f/startup" "$fixsrc/startup/entry.S" "$fixsrc/startup/startup.c"
    clang $target -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -O1 \
        -fuse-ld=lld -s -Wl,--build-id=none \
        -o "$f/errors" "$fixsrc/errors/errors.c"
    clang $target -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -O1 \
        -fuse-ld=lld -s -Wl,--build-id=none \
        -o "$f/regions" "$fixsrc/regions/regions.c"
    clang $target -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -O1 \
        -fuse-ld=lld -s -Wl,--build-id=none \
        -o "$f/inet" "$fixsrc/inet/inet.c"
    clang $target -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -O1 \
        -fuse-ld=lld -s -Wl,--build-id=none \
        -o "$f/vfork" "$fixsrc/vfork/vfork.c"
    clang $target -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -O1 \
        -fuse-ld=lld -s -Wl,--build-id=none \
        -o "$f/script" "$fixsrc/script/script.c"
    cp -p "$fixsrc"/script/script-* "$f/"
    clang $target -nostdlib -static -ffreestanding -fno-builtin -fno-stack-protector -O1 \
        -fuse-ld=lld -s -Wl,--build-id=none \
        -o "$f/limits" "$fixsrc/limits/limits.c"
    for n in args tls heap clock files tools transport; do
        musl_static "$fixsrc/static/$n.c" "$f/$n"
    done
    local dynflags=(--target=x86_64-linux-musl -nostdinc -isystem "$root/usr/include"
        -isystem "$(clang -print-resource-dir)/include" -nostdlib -fuse-ld=lld -O2 -Wall -s -Wl,--build-id=none)
    clang "${dynflags[@]}" -fPIC -shared -Wl,-soname,libl4tls.so -o "$f/libl4tls.so" \
        "$fixsrc/dynamic/tlslib.c" "$root/usr/lib/libc.so"
    clang "${dynflags[@]}" -fPIE -pie -Wl,--dynamic-linker=/lib/ld-musl-x86_64.so.1 -Wl,-z,now -Wl,-rpath,/fixtures \
        -o "$f/dynamic" "$root/usr/lib/crt1.o" "$root/usr/lib/crti.o" "$fixsrc/dynamic/dynamic.c" \
        "$f/libl4tls.so" "$root/usr/lib/libc.so" "$root/usr/lib/crtn.o"
    clang --target=x86_64-linux-musl -nostdinc -isystem "$root/usr/include" \
        -isystem "$(clang -print-resource-dir)/include" \
        -nostdlib -fuse-ld=lld -O2 -Wall -s -Wl,--build-id=none \
        -Wl,--dynamic-linker=/lib/ld-musl-x86_64.so.1 -Wl,-z,now \
        -o "$f/xclient" "$root/usr/lib/crt1.o" "$root/usr/lib/crti.o" \
        "$fixsrc/xclient/xclient.c" -L"$root/usr/lib" -lX11 -lc "$root/usr/lib/crtn.o"
    python3 "$here/check_hashes.py" --print "$f" \
        hello startup errors regions vfork script limits args tls heap clock files tools transport dynamic libl4tls.so xclient
}

# strace of one command; stdout and the exit status are kept beside it.
trace_one() {
    local name="$1"
    shift
    guest /bin/sh -c '
        name="$1"; shift
        cd /work
        strace -f -qq -s 48 -o "/out/$name.strace" "$@" >"/out/$name.stdout" 2>"/out/$name.stderr"
        echo $? >"/out/$name.status"
    ' sh "$name" "$@"
}

cmd_trace() {
    need bwrap python3 magick
    rm -rf "$out" "$xsock"
    mkdir -p "$out" "$xsock" "$root/work"
    rm -rf "$root/work"/*

    trace_one hello /fixtures/hello
    trace_one startup env -i A=1 B=two /fixtures/startup x 'y z'
    trace_one errors /fixtures/errors
    trace_one regions /fixtures/regions
    trace_one vfork /fixtures/vfork
    trace_one script /fixtures/script
    trace_one limits /fixtures/limits
    # An ordinary user, as the reference was taken: root in this user namespace
    # is refused setgroups, which real root is not (the fixture checks both).
    SSLX_PROFILE_UID=1000 trace_one inet /fixtures/inet /work
    trace_one args env -i A=1 B=two /fixtures/args x 'y z'
    trace_one tls /fixtures/tls
    trace_one heap /fixtures/heap
    trace_one clock /fixtures/clock
    trace_one files-write /fixtures/files write /work
    trace_one files-check /fixtures/files check /work
    trace_one files-remove /fixtures/files remove /work
    trace_one files-exclusive /fixtures/files exclusive /work
    trace_one files-append /fixtures/files append /work
    trace_one files-positioned /fixtures/files positioned /work

    # L3: the BusyBox applets of the profile, on a prepared tree.
    guest /bin/sh -c 'mkdir -p /work/tree/a/b && printf "one\ntwo three\n" >/work/tree/a/f.txt && printf "x\n" >/work/tree/z'
    trace_one bb-echo /bin/busybox.static echo hello world
    trace_one bb-cat /bin/busybox.static cat /work/tree/a/f.txt
    trace_one bb-ls /bin/busybox.static ls -1 /work/tree /work/tree/a
    trace_one bb-pwd /bin/busybox.static pwd
    trace_one bb-wc /bin/busybox.static wc /work/tree/a/f.txt
    trace_one bb-mkdir /bin/busybox.static mkdir -p /work/tree/new/deeper
    guest /bin/sh -c 'cd /; /bin/busybox.static pwd >/out/bb-pwd-root.stdout 2>/out/bb-pwd-root.stderr; echo $? >/out/bb-pwd-root.status'
    SSLX_PROFILE_DAC=1 guest /bin/sh -c 'rm -rf /work/l3-private /work/l3-mode /work/l3-transfer'
    SSLX_PROFILE_DAC=1 trace_one tools /fixtures/tools
    SSLX_PROFILE_UID=1000 trace_one tools-denied /fixtures/tools denied
    trace_one bb-cat-missing /bin/busybox.static cat /work/tree/missing
    # /dev/null from a shell: redirected to, read, and opened with O_CREAT.
    trace_one bb-null /bin/sh -c 'echo gone >/dev/null; echo hidden 2>/dev/null >&2; cat /dev/null; wc -c </dev/null; echo kept'

    trace_one dynamic /fixtures/dynamic

    # L4: a dynamic program with no display, using two libraries besides libc.
    guest /bin/sh -c 'printf "{\"a\":[1,2,3],\"s\":\"abbbc\"}\n" >/work/in.json'
    trace_one jq /usr/bin/jq -c '{d: (.a | map(. * 2)), m: (.s | test("ab+c"))}' /work/in.json
    # The two failures L4 must reproduce, in a tree that lacks libonig, and
    # one that lacks the interpreter. strace follows chroot into the program.
    guest /bin/sh -c '
        for t in nolib nointerp; do
            mkdir -p /work/$t/usr/bin /work/$t/usr/lib /work/$t/lib
            cp /usr/bin/jq /work/$t/usr/bin/
            cp /usr/lib/libjq.so.1 /work/$t/usr/lib/
        done
        cp /lib/ld-musl-x86_64.so.1 /work/nolib/lib/'
    trace_one jq-missing-lib chroot /work/nolib /usr/bin/jq --version
    trace_one jq-missing-interp chroot /work/nointerp /usr/bin/jq --version

    trace_x11 xclient /fixtures/xclient
    trace_x11 xeyes /usr/bin/xeyes
    echo "profile.sh: outputs in $out"
}

# An X client against Xvfb, through the recording proxy, with the pointer
# moved to known positions and a screenshot of each.
trace_x11() {
    local name="$1" prog="$2"
    local xvfb_pid proxy_pid client_pid
    rm -f "$xsock"/X0 "$xsock"/X1
    guest Xvfb :0 -screen 0 640x480x24 -nolisten tcp -noreset >"$out/$name.xvfb.log" 2>&1 &
    xvfb_pid=$!
    for _ in $(seq 100); do [ -S "$xsock/X0" ] && break; sleep 0.1; done
    python3 "$here/x11ctl.py" "$xsock/X0" warp 320 240
    python3 "$here/x11rec.py" --listen "$xsock/X1" --upstream "$xsock/X0" \
        --log "$out/$name.x11" --toplevel "$out/$name.toplevel" 2>/dev/null &
    proxy_pid=$!
    for _ in $(seq 100); do [ -S "$xsock/X1" ] && break; sleep 0.1; done

    guest /bin/sh -c '
        name="$1"; shift
        cd /work
        DISPLAY=:1 strace -f -qq -s 48 -o "/out/$name.strace" "$@" >"/out/$name.stdout" 2>"/out/$name.stderr"
        echo $? >"/out/$name.status"
    ' sh "$name" "$prog" &
    client_pid=$!
    for _ in $(seq 100); do [ -s "$out/$name.toplevel" ] && break; sleep 0.1; done
    sleep 1

    local i=0
    for pos in "75 50" "0 0" "149 99" "100 20" "400 300" "620 10" "10 460"; do
        # shellcheck disable=SC2086
        python3 "$here/x11ctl.py" "$xsock/X0" warp $pos
        sleep 0.5
        guest /bin/sh -c 'xwd -root -silent -display :0 >/out/shot.xwd'
        magick "$out/shot.xwd" -crop 220x170+0+0 +repage -strip -define png:exclude-chunks=date,time "$out/$name-$i-${pos// /x}.png"
        rm -f "$out/shot.xwd"
        i=$((i + 1))
    done

    if [[ "$name" == xeyes ]]; then
        python3 "$here/x11ctl.py" "$xsock/X0" resize "$(cat "$out/$name.toplevel")" 210 130
        python3 "$here/x11ctl.py" "$xsock/X0" warp 400 300
        sleep 0.5
        guest /bin/sh -c 'xwd -root -silent -display :0 >/out/shot.xwd'
        magick "$out/shot.xwd" -crop 210x130+1+1 +repage -strip -define png:exclude-chunks=date,time "$out/xeyes-resized-400x300.png"
        # Measure the region Xeyes repaints independently of x11d. Pixels
        # still magenta after Expose have no content defined by this client.
        local child
        child=$(python3 "$here/x11ctl.py" "$xsock/X0" children "$(cat "$out/$name.toplevel")")
        python3 "$here/x11ctl.py" "$xsock/X0" background "$child" 0xff00ff
        sleep 0.5
        guest /bin/sh -c 'xwd -root -silent -display :0 >/out/shot.xwd'
        magick "$out/shot.xwd" -crop 210x130+1+1 +repage -strip -define png:exclude-chunks=date,time "$out/xeyes-resized-painted-domain.png"
        rm -f "$out/shot.xwd"
    fi
    python3 "$here/x11ctl.py" "$xsock/X0" delete "$(cat "$out/$name.toplevel")"
    for _ in $(seq 50); do kill -0 "$client_pid" 2>/dev/null || break; sleep 0.1; done
    if kill -0 "$client_pid" 2>/dev/null; then
        echo "profile.sh: $name did not exit on WM_DELETE_WINDOW" >&2
        kill "$client_pid" || true
    fi
    wait "$client_pid" || true
    kill "$proxy_pid" "$xvfb_pid" 2>/dev/null || true
    wait "$proxy_pid" "$xvfb_pid" 2>/dev/null || true
}

case "${1:-}" in
    setup|setup-xterm|setup-wget-https|setup-python|setup-ytdlp) cmd_setup ;;
    fixtures) cmd_fixtures ;;
    trace) cmd_trace ;;
    all) cmd_setup; cmd_fixtures; cmd_trace ;;
    *) sed -n '2,17p' "$0"; exit 2 ;;
esac
