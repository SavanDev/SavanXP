# Time

Which clock the kernel reads for what, and why the answer changes inside a
hypervisor. Everything that is paced -- `sleep_ms`, `poll` deadlines, the TCP
retransmission timer, the frame clock of a game, the audio feed -- hangs off
what is written here.

## Two clocks, one job each

| | `timer::ticks()` | `process::now_ms()` / `timer::monotonic_ms()` |
| --- | --- | --- |
| What it is | how many timer interrupts arrived | the wall clock |
| Source | the interrupt handler, `+1` per tick | a free-running counter (below) |
| Good for | CPU accounting (`cpu_ticks`, see [`SYSTEM_MONITORING.md`](../userland/SYSTEM_MONITORING.md)) | every deadline in the system |
| Never use it for | measuring time | deciding who got the CPU |

Counting interrupts is not a clock: an interrupt that cannot be delivered --
because the previous handler is still running with `IF=0`, or because the
hypervisor is coalescing -- is time the counter never sees. That is why every
deadline in the kernel is measured with the wall clock and the tick is only the
*heartbeat* that goes and checks whether the deadlines came due.

## The wall clock is not the TSC

The obvious free-running counter is the TSC, and on bare metal it is the right
one: `rdtsc` is a couple of cycles and, on any CPU worth the name, it advances
at a constant rate regardless of frequency scaling.

Inside a hypervisor it stops being the right one, because there are two
different times and the TSC measures the wrong one:

- **Host time** -- the clock on the wall. The TSC follows this.
- **Virtual time** -- the machine's own time, which the hypervisor slows down
  when the guest asks for more CPU than it is being given, and speeds back up
  afterwards. The RTC, the PIT, the ACPI PM timer and the *emulated devices*
  all follow this one.

Measured in VirtualBox with the guest busy (`clocktest`, three spinning
children): the TSC counted **67 seconds while the RTC advanced 12** -- 561% of
real time. Idle, the two agree.

A wall clock that runs 5x fast is not a cosmetic problem. Anything that produces
work at a rate ("how much has to happen since last time") produces five times
too much of it, and it lands on devices that are running on virtual time.

## What that did to the audio

The clearest case, and the one that forced this decision. An audio producer
(Doom, ccleste) mixes *elapsed-worth* of samples once per frame and writes them;
the DAC drains at its own pace. Producer and consumer only stay in step while
both agree on what a millisecond is.

With the wall clock on the TSC, in VirtualBox, with Doom running
(`ac97-stats:`, same build, same VM, only the clock changed):

```
TSC:      real=17573 ms  audio=7895 ms  drops=1319   <- half the audio thrown away
PM timer: real= 4886 ms  audio=4886 ms  drops=0      <- exact
```

`drops` are periods the driver refused because the ring was full: the
producer offered roughly three times more audio than the device could take, and
what did not fit was dropped. That is what a chopped-up sound is.

## The rule

**The wall clock is the ACPI PM timer when the machine exposes a usable one,
and the TSC otherwise** (`timer::adopt_pm_timer`, called from `kernel_main`
right after `acpi::initialize`).

The PM timer is a free-running counter at 3.579545 MHz declared by the FADT. It
has the two properties the job needs at once:

- it is a *counter*, so it does not lose time when the machine halts -- which
  is what disqualified counting ticks;
- it is driven by virtual time, so it agrees with the emulated devices.

"Usable" means **32 bits** (`TMR_VAL_EXT` in the FADT flags). The 24-bit
variant wraps every 4.7 s, and there is no honest way to know how many wraps
happened if nobody read it in that window; the TSC may drift, but it never
loses a chunk of time at once. Today that means VirtualBox (32-bit, port
0x4008) gets the PM timer and QEMU (24-bit, port 0x608) stays on the TSC --
where it measures 99-101% of real time anyway.

The boot log says which one is in use:

```
timer: wall clock from the ACPI PM timer (0x4008, 32 bits)
timer: 24-bit ACPI PM timer (0x608), the wall clock stays on the TSC
```

The TSC is still calibrated and still used: it is the fallback, it is what
`timer::tsc_khz()` reports as the processor speed, and it is the anchor the PM
timer clock starts from so the wall clock does not jump when it is adopted.

## Diagnosing a clock problem

Three instruments, all on `/dev/serial`, all comparing something against
something else -- a clock on its own always looks right.

| Line | Compares | Read it as |
| --- | --- | --- |
| `timer-stats:` | ticks delivered vs. wall clock | interrupts the kernel never got. **Only as good as the wall clock:** with a runaway TSC it reported 52-62% lost where the truth was 2% |
| `ac97-stats:` | audio accepted vs. wall clock | `real` ≈ `audio` is a healthy feed; `drops` is audio thrown away because the producer ran ahead |
| `clock-smoke` | wall clock vs. the RTC, spinning / sleeping / under load | the wall clock itself, against the only reference the guest cannot fake. **The load phase is the one that matters** -- idle, a bad clock looks fine |

The trap worth remembering: when the wall clock is the thing that is broken,
every measurement taken with it is wrong in a way that looks like a different
bug. `timer-stats` blamed lost interrupts, `windowd` reported plausible frame
times, and the actual fault was that the ruler had changed length.

## The other clock: the calendar date

The wall clock above measures *intervals* -- how long until a deadline, how
much audio one frame owes. It never says what day it is. The calendar date
is a separate clock with a separate source: the CMOS RTC, read through ports
`0x70`/`0x71` (`kernel/rtc.cpp`, `include/kernel/rtc.hpp`).

Inside the kernel the date is UTC, always: `rtc::epoch_seconds()`, `struct
savanxp_realtime`, `sxn_system_time()`, SxFS `mtime`, `ntpsync`. Local time is
presentation. The kernel holds the system's zone, a POSIX `TZ` string, and the
RTC mode in `/system/time.cfg`, read once at boot (`time: zone <-03>3, rtc
utc`); userland asks for the string (`sxn_timezone_get`, `timezone_get`) and
does the arithmetic itself with the shared `tzrule` module. Two hardware
formats insist on local time and are converted at the edge: the chip in
`local` mode (`kernel/rtc.cpp` subtracts `rtc_offset` on every read and adds
it on every write) and FAT stamps (`get_fattime`). The decisions, and why
there is no IANA database, are in
[`TIMEZONE_ROADMAP.md`](../roadmaps/open/TIMEZONE_ROADMAP.md).

The read path distrusts the chip. It waits out the update cycle, reads twice,
and only believes the value when both reads agree, so a date never mixes two
seconds. It preserves whatever mode the chip is in (BCD or binary, 12 or 24
hour) instead of forcing one. The year is two digits plus 2000, which is why
the writable range below ends where it does.

### File times read it once

`rtc::epoch_seconds()` gives seconds since 1970 for file modification times,
and `rtc::epoch_ns()` the same clock in nanoseconds, from one anchor, so the
seconds are always the nanoseconds divided by 10^9. Every subsystem's date
reads it: `SXN_SYS_SYSTEM_TIME` and `SXN_SYS_SYSTEM_TIME_NS`, the C library's
`time()`, `gettimeofday()` and `CLOCK_REALTIME`, and Linux's. It reads the
chip the first time it is asked and lets the monotonic clock carry it from
there, because a read waits out the chip's update cycle and a
write path cannot pay that on every call. `write_time()` makes the next call
read the chip again, so `date` and `ntpsync` reach file times too.

It never writes anything. SxFS calls it halfway through a metadata change,
after taking its snapshot, so when it notices a DST transition in `local`
mode it only marks the chip rewrite due; `rtc::run_deferred()` does it from
`storage_safe_point()` (process.cpp), at the start of the next system call
or tick, file first and chip second, retrying a failed one a minute later.

The zone, the mode, `rtc_offset` and the epoch cache have no lock of their
own: the big kernel lock serializes every path that reaches them, and boot
touches them before any other core schedules. `kernel/rtc.cpp` checks it on
each entry (`require_serialized`) and panics with `rtc: time zone state
reached without the kernel lock` when a caller has neither.

## Setting it: `date` and `SET_REALTIME`

`SAVANXP_SYS_REALTIME` (37) reads the date into a `struct savanxp_realtime`
(`include/abi/savanxp_abi.h`); `SAVANXP_SYS_SET_REALTIME` (63) writes it back
(`realtime()` / `set_realtime()` in the SDK). The `valid` flag is output-only
and is ignored on input.

The kernel accepts years **2000..2099** in UTC with a leap-aware day check
(`rtc::valid_time`): the UTC year is checked before applying `rtc_offset`, and
in `local` mode the value shifted onto the chip must also stay within
2000..2099. A bad date returns `-EINVAL` without touching the chip, and a chip
that never leaves its update cycle returns `-EIO` instead of hanging the
caller. The write freezes the chip with the SET bit so all seven
registers land on the same second, recomputes the weekday, then releases it.

`/bin/date` is POSIX's face: bare it prints local time with the zone's
abbreviation, `-u` prints UTC, and six arguments set the clock in UTC and
re-read it. SUN sets the date with `sxn_set_system_time`, a UTC instant, with
the same limits and errors; `tz --time` and the *Date and Time* dialog read
what the user types as local time and convert it with `tzrule`:

```bash
date
date -u
date YYYY MM DD HH MM SS   # UTC
tz                         # zone, RTC mode, local time and UTC
tz '<-03>3'                # set the zone (elevated)
tz --rtc local             # keep the chip in local time (elevated)
tz --time "2026-12-07 09:00:00"   # set the date as local time (elevated)
```

`date-smoke` (`datetest`) sets a known date mid-minute, re-reads it (the
second tolerates +1 for the tick boundary), proves month 13 comes back
`-EINVAL` with the chip untouched, and restores whatever time was there.

## Syncing it: `ntpsync` and SNTP

`/bin/ntpsync` is a one-shot SNTP client (RFC 4330, mode 3) over UDP
(`subsystems/posix/userland/ntpsync_lib.c`): numeric IPv4 only -- no DNS,
like the rest of the stack -- default port 123, 5 s timeout.

```bash
ntpsync <ipv4> [port]   # UTC
```

Network time becomes system time with suspicion, because whatever arrives
over UDP decides the machine's date. The reply must be mode 4, version 3 or
4, stratum 1..15 (0 is kiss-of-death, 16 is unsynchronized), with a non-zero
transmit stamp; the result lands in a sane window, 2020-01-01..2036-02-07,
where the floor rejects garbage and the ceiling is the 32-bit era wrapping
in 2036. Delay is compensated the cheap honest way -- transmit plus `rtt/2`,
measured with `uptime_ms`, in integer milliseconds because userland runs
without SSE. The tool applies the result through `SET_REALTIME` and reports
the applied time, the round trip, and the adjustment in seconds.

`ntp-smoke` (`ntptest`) syncs against the deterministic host fixture
(`tools/ntp_server.py`), checks the RTC landed within a second of what was
applied, checks a closed port fails instead of hanging or writing garbage,
and restores the original time.

## Can the date be believed?

A certificate is valid between two dates, so TLS needs to know not only what
the date is but whether to trust it. A machine whose CMOS battery died boots
in 2000, or on its firmware's build date; checked against that, every
certificate looks not yet valid, or an expired one looks fine. `rtc::
civil_status()` answers, and SUN's `sxn_clock_status` and POSIX's
`clock_status` carry it out:

- **valid** when the machine gave a date and it lies between the **floor**
  and the **ceiling**. The floor (`rtc::kCivilFloor`, 2026-11-01 UTC) is a
  date no correct clock can be earlier than: this system did not exist
  before it. It moves forward at each release, the way systemd's
  `TIME_EPOCH` does. The ceiling is 2100-01-01, where the chip's two-digit
  year ends.
- **source** says where the date came from: `NONE` (the chip gave nothing),
  `RTC` (read at boot, unconfirmed) or `SET` (set since boot through
  `SET_REALTIME`, by `date` or `ntpsync`).
- **reason** says why not: `NO_DATE`, `BEFORE_FLOOR`, `AFTER_CEILING`.

A date the floor accepts can still be wrong -- the floor catches a dead
battery, not a clock someone set to last year. An `RTC` source is the chip's
word alone; `ntpsync` is how to confirm it, and nothing yet runs it at boot.
QEMU starts its RTC at the host's *local* time (`run_qemu.py`, `-rtc
base=localtime`), which the default `rtc=utc` mode takes as UTC: hours off,
which matters only for a certificate issued within those hours. The
time-zone scenarios set `-rtc base=` themselves (`TIMEZONE_SCENARIOS` in
`run_smoke.py`).

## Showing it: the taskbar clock and calendar

The taskbar (`system/desktop/desktop_taskbar.c`) shows a
sunken `HH:MM` readout in local time (`desktop_realtime` asks the kernel for
the zone on each poll, so a change shows at once), with an `uptime_ms`
fallback when no valid RTC exists. Clicking it toggles the clock popup
(`desktop_clock.c`, 178x208), a popup window of the `desktop` process: a
W2K-style month grid, Monday-first with Spanish day labels, the local day
highlighted, a live `HH:MM:SS` footer, and a *Date and Time...* button that
opens `timedate` and closes the popup. The clock button toggles it and a
press outside closes it.

## Which test proves which clock

| Test | Proves | Against |
| --- | --- | --- |
| `clock-smoke` | the wall clock (intervals) | the RTC, spinning / sleeping / under load |
| `date-smoke` | setting the date | a re-read, a rejection, and a restore |
| `ntp-smoke` | syncing the date over the network | a host fixture plus a closed port |
| `native-test`, `date-smoke` | whether the date can be believed | QEMU's RTC; a date set, set before the floor, restored |
| `tzrule-test` | parsing `TZ` strings, DST transitions, folds and gaps | host arithmetic, northern and southern zones |
| `rtc-test` | `rtc::valid_time` year limits with 0, negative and positive `rtc_offset` | host `kernel/rtc.cpp` over a fake `/system/time.cfg` |
| `native-test` | the zone and mode calls, `sxn_set_system_time` | a set, a refusal and a restore |
| `tz-smoke` | the boot correction of a stale `rtc_offset` | a chip left on EST in July |
| `tz-transition-smoke` | a DST transition crossed while running | a chip five minutes before spring forward |
| `timedate-smoke` | the dialog's date path | a typed local date in two zones, a refusal, a set |

A bad wall clock looks like lost interrupts or chopped audio; a bad date
looks like nothing at all until something stamps a file. That is why the
first row compares two clocks and the other two restore the one they moved.
