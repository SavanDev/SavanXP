# Changelog

Record of user-visible changes per version for SavanXP. This file holds the
changes not released yet; each released version has its own file in
[`docs/changelog/`](docs/changelog/), listed under "Previous versions".

## [Unreleased]

### Added

- **POSIX `lseek` and the `stat` family carry 64-bit offsets and sizes (SDK 2.1).** `struct stat`'s `st_size` is an
  `off_t`, filled by the new `SAVANXP_SYS_STAT64`/`FSTAT64` (`savanxp_stat64`, `savanxp_fstat64`); the older `STAT` and
  `STAT_EX` answer `EOVERFLOW` for a file past 4 GiB - 1. Programs already installed keep working.

### Changed

- **A seek, size or write past what a file's volume can store is refused, in SUN and POSIX alike:** `EINVAL` for a
  seek, `EFBIG` for a size or a write (`fs::Driver::max_file_size`; 4 GiB - 1 on SxFS v2 and FAT, where an offset past
  it used to wrap modulo 2^32).

### Fixed

- **A Linux program's signal handler runs before the call that a child's exit woke returns.** A parent waiting in
  `wait4` sometimes got its child before its SIGCHLD handler had run: a thread resumed by another's exit, or by an idle
  core's reschedule, reached user mode without its pending signals delivered (`linux-hello`'s `signals` case).

## Previous versions

- [0.4.4](docs/changelog/v0.4.4.md) — 2026-12-10
- [0.4.3](docs/changelog/v0.4.3.md) — 2026-11-17
- [0.4.2](docs/changelog/v0.4.2.md) — 2026-11-06
- [0.4.1](docs/changelog/v0.4.1.md) — 2026-10-23
- [0.4.0](docs/changelog/v0.4.0.md) — 2026-10-08
- [0.3.4](docs/changelog/v0.3.4.md) — 2026-08-28
- [0.3.3](docs/changelog/v0.3.3.md) — 2026-07-09
- [0.3.2](docs/changelog/v0.3.2.md) — 2026-07-03
- [0.3.1](docs/changelog/v0.3.1.md) — 2026-07-02
- [0.3.0](docs/changelog/v0.3.0.md) — 2026-06-18
- [0.2.2](docs/changelog/v0.2.2.md) — 2026-04-01
- [0.2.1](docs/changelog/v0.2.1.md) — 2026-03-30
- [0.2.0](docs/changelog/v0.2.0.md) — 2026-03-22
- [0.1.4](docs/changelog/v0.1.4.md) — 2026-03-19
- [0.1.3](docs/changelog/v0.1.3.md) — 2026-03-17
- [0.1.2](docs/changelog/v0.1.2.md) — 2026-03-14
- [0.1.1](docs/changelog/v0.1.1.md) — 2026-03-10
- [0.1.0](docs/changelog/v0.1.0.md) — 2026-03-08
