# Linux profile: yt-dlp

> **Status: done (2026-12-16).** Y1 to Y3 landed and every line of
> [Done when](#done-when) holds: `linux-ytdlp` passes, and its longest
> kernel-lock hold under KVM is in line with the Python profile's. Not
> covered: merging separate audio and video (no `ffmpeg`), `flock`, `epoll`
> and `prctl` (each with its measured fallback), and the manual download of
> a public video, which stays outside the repeatable gate. This is the
> profile that follows [HTTPS with Python](LINUX.md#https-with-python) in
> [LINUX.md](LINUX.md#profiles).

The consumer is Alpine's unchanged yt-dlp, run by the pinned Python 3.14 of
the Python profile. It downloads a media file over HTTPS from a controlled
fixture, with certificate checks on. A public video owned by the user is a
separate, manual check: the repeatable gate never reaches the Internet.

## Reference packages

[`ytdlp.lock`](../../subsystems/linux/profile/ytdlp.lock) pins two packages
from `v3.24/community`, both checked with `apk verify` against Alpine's
signing keys:

| Package | Files | SHA-256 of the `.apk` |
| --- | --- | --- |
| `yt-dlp-core` 2026.11.23-r0 | 1053 | `1e69566c9393a81e44b9405296422225bc292f126c02130778452172fb9e544f` |
| `yt-dlp-core-pyc` 2026.11.23-r0 | 1043 | `25c8730a0fb3799a1c20ee1e207a1dfffa6421504540d4e51f7456a7fd5ee2ff` |

**`yt-dlp-core`, not `yt-dlp`.** The `yt-dlp` package is a meta-package
whose dependencies include `ffmpeg`, `py3-brotli`, `py3-mutagen`,
`py3-pycryptodomex`, `py3-websockets` and `yt-dlp-ejs`. `yt-dlp-core` needs
only `python3`. Without ffmpeg, yt-dlp downloads a single file and does not
merge separate audio and video streams; that is the scope of this profile.
The program is pure Python: no ELF file beyond the Python profile's.

## Reference trace

Taken on Linux in a `bwrap` sandbox holding the Alpine 3.24.4 minirootfs,
the Python profile's packages and the two above, under `strace -f`.

- **Fixture:** `clip.webm`, 30,477 bytes, 2 s of `testsrc2` at 160x90 with
  a 440 Hz tone (VP9 and Opus, made with ffmpeg's `-bitexact` flags), and
  `page.html`, a page whose `<video src>` names it.
- **Server:**
  [`media_server.py`](../../subsystems/linux/profile/media_server.py), two
  HTTPS ports on `127.0.0.1`. One serves a leaf for `media.sslx.test` from a
  throwaway test root; the other a self-signed leaf for the same name.
  `/etc/hosts` maps the name, and `SSL_CERT_FILE` names the test root as the
  only trust anchor. yt-dlp has no `--ca-certificate`; without `certifi`,
  which `yt-dlp-core` does not pull in, it uses OpenSSL's default paths,
  which honour that variable.

| Case | Command | Result on Linux |
| --- | --- | --- |
| direct | `yt-dlp -o '/work/direct.%(ext)s' https://media.sslx.test:PORT/clip.webm` | 0, file identical to `clip.webm` |
| page | `yt-dlp -o '/work/page.%(ext)s' https://media.sslx.test:PORT/page.html` | 0, file identical, generic extractor |
| rogue | the direct command against the self-signed port | 1, `CERTIFICATE_VERIFY_FAILED`, no file |

No cache directory is created. yt-dlp looks under `/etc` and `$HOME` for
its configuration files and plugin folders, and finds none.

### What it asks of the kernel

**One thread.** No `clone`, `futex` or `set_robust_list` in any case.

**Child processes.** Python's `subprocess` starts each with `vfork`, then
`execve` searched along `PATH`, with `pipe2`, `dup2`, `close` and a
`rt_sigaction` walk in the child, and the parent waits with `wait4`:

| Child | Started by | Exists in the guest |
| --- | --- | --- |
| `file -b /usr/bin/python3.14` | `platform.architecture()` | No: `execve` fails, the child exits 255 |
| `uname -p` | `platform.processor()` | BusyBox applet (`bin/uname`) |
| `ffmpeg -bsfs` | yt-dlp's ffmpeg probe | No |
| `/sbin/ip link` | `uuid.getnode()`, page case only | BusyBox applet; it opens an `AF_NETLINK` socket |

**Everything else** is already answered by SSLX: the file calls, `mmap`,
`mremap` and `mprotect`, `getdents64`, `rename` of the `.part` file,
`readv`, `sysinfo`, `getrandom` and the TCP client path the Python gate
brought (nonblocking `connect`, `poll`, `SO_ERROR`, `TCP_NODELAY`). The
`ioctl` requests are `FIONBIO`, `TIOCGWINSZ` (answered `ENOTTY` off a
terminal) and `FIOCLEX`.

Five calls SSLX does not have, and `FIOCLEX`, which it answers `ENOTTY`:

| Call | Asked for | Without it (measured) |
| --- | --- | --- |
| `vfork` | each child | Python falls back to `fork` |
| `epoll_create1` | `selectors` choosing its default | `selectors` uses `poll` |
| `flock` | locking the `.part` file | yt-dlp downloads without the lock |
| `prctl(PR_SET_NAME)` | naming the process | ignored |
| `statfs("/selinux")` | a probe at start-up | ignored |
| `ioctl(FIOCLEX)` | close-on-exec of a socket | Python uses `fcntl` |

"Measured": the direct and page cases were run again with `strace -e
inject=...:error=ENOSYS` on the five calls. Both still return 0 with the
exact file. So SSLX's call set is already enough for the gate.

### The cost: `fork` copies the whole process

Because `vfork` falls back to `fork`, each child costs a full `fork`, and
SSLX's `fork` copies every present page of the parent at once
(`vm::clone_address_space`), inside the system call, under the kernel lock.
Measured on Linux at each `subprocess` start:

| Case | Children | Resident size at each start |
| --- | --- | --- |
| direct | 3 | 38, 38, 46 MB |
| page | 4 | 38, 38, 62, 68 MB |

That is 120 to 210 MB copied with the lock held for one download. The
[kernel lock rule](../../AGENTS.md#code-that-runs-under-the-kernel-lock)
forbids it, and under QEMU without KVM it would take seconds. **This is the
one piece of kernel work the profile needs.**

## Plan

1. **Y1: the Python profile again. Done 2026-12-16.** Alpine had replaced
   Python 3.14.10-r2 with 3.14.11-r0, `sqlite-libs` 3.53.4-r0 with 3.54.1-r1
   and `libffi` 3.8.2-r0 with 3.8.3-r0, and the mirror returned 404 for the
   old files. `python.lock`, `alpine.lock` and `python-runtime.json` now pin
   the new packages (signatures checked with `apk verify`). On Alpine the
   Python gate's command gives the reference results (1, 1, and 0 with the
   64-byte body), with one thread and calls SSLX already answers, and
   `linux-python-https` passes.
2. **Y2: `vfork` without a copy. Done 2026-12-16.** The parent lends its
   address space to the child and is parked until the child's `execve` or
   end gives it back; nothing is copied, whatever the size of the space
   ([USER_ADDRESS_SPACE.md](../kernel/USER_ADDRESS_SPACE.md#lending-the-space-vfork)).
   Linux has it as call 58, with a libc-free `vfork` fixture whose Linux
   reference `linuxtest` reproduces; POSIX as `vfork` (`SAVANXP_SYS_VFORK`),
   asserted by `vforktest` in the core smoke. A process with other threads
   cannot lend its space and gets a `fork`. Copy-on-write `fork` was not
   needed; taking `fork`'s copy out of the kernel lock is slice 5.8 of
   [SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md).
3. **Y3: the runtime and the smoke. Done 2026-12-16.**
   `ytdlp.lock` joins the Python
   profile's staging (`tools/linux_xterm_profile.py`, `profile.sh
   setup-ytdlp`), `ytdlp-runtime.json` pins the staged tree as
   `python-runtime.json` does, and the `linux-ytdlp` scenario runs the three
   cases from xterm against `tools/tls_fixture.py`, which serves `clip.webm`
   and a page naming it. The first run in the guest found what the trace on
   Linux could not show, each closed in SSLX or the kernel with its own
   assertion:
   - yt-dlp is a `#!` script, which `execve` did not run (the `script`
     fixture);
   - `pipe` kept a reference of its own to each end, so `a | b` from a shell
     never ended (the pipeline in `linux-tools`);
   - the `subprocess` child closes descriptors up to `RLIMIT_NOFILE`, and
     without `getrlimit`/`prlimit64` it looped on garbage (the `limits`
     fixture);
   - the system had no `/dev/null`, so a shell's `2>/dev/null` failed the
     whole command (`nativetest`, `bb-null` in `linux-tools`);
   - the `execve` of a dynamic program from a `vfork` child ran the 32 KiB
     kernel stack dry, with two 8 KiB address-space records on it, and
     corrupted the kernel heap: they live on the heap now;
   - Python frees its memory in scattered pages, more holes than the page
     allocator's 2048-run table held, and the overflow was lost, about
     100 MiB a download: it goes on a spill list now
     ([MEMORY_REGIONS.md](../kernel/MEMORY_REGIONS.md#the-physical-page-allocator),
     `physical-memory-test`);
   - listing the extractor directory (942 entries) and its `__pycache__`
     (940) ran the VFS node pool (2048) dry, `ENOSPC`. VFS-C slice 7
     ([VFS_ROADMAP.md](../roadmaps/open/VFS_ROADMAP.md)) removed the cause: a
     lookup publishes one name and a listing none. The pool went to 8192 for a
     few hours as a stopgap and is back at 2048.

   `flock` (73), `epoll_create1` (291) and `prctl` (157) stay unimplemented,
   with the fallbacks measured above. The first cycle's free memory is only
   reported, not asserted: it fills the bounded SxFS metadata cache and the
   VFS pool, which stay filled; the second and third must give back what they
   take, within 1 MiB.

   The longest kernel-lock hold: before VFS-C, `linux-ytdlp` held it 135 ms
   in one Linux `stat`, which published all 942 nodes of the extractor
   directory. With VFS-C slice 7 merged, under KVM, its longest hold is
   34 ms, in a native call (#4154) that `linux-python-https` also holds for
   up to 37 ms; no Linux call is among its longest holds. Lost ticks: up to
   577 ms in a 2-second window, against 408 ms for `linux-python-https` on
   the same build, down from 847 ms.

The other rows of the table above stay unimplemented: each has a measured
fallback, and a call is added when a consumer needs it. `flock` is the
first candidate if two downloads to one file ever matter.

### Done when

From xterm on the SavanXP desktop, the pinned yt-dlp:

- saves the exact `clip.webm` from the direct URL and from the page, exit 0;
- fails the self-signed server with `CERTIFICATE_VERIFY_FAILED`, exit 1 and
  no file;
- starts its children with `vfork`, and the longest kernel-lock hold under
  KVM (`smp-stats:`) is no longer than before the profile;
- leaves no child, socket or `.part` file behind.
