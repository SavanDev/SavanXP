# MIDI: from Doom's music to a system synthesizer

Status: **not started**. Nothing in this plan has landed; phase M0 comes
first and may reorder what follows it.

`libsxmidi` ([MIDI.md](../../media/MIDI.md)) was written for one consumer,
the Doom port, and it shows: it takes a whole Standard MIDI File and writes
the format `sx_audio_mixer` consumes. This page is the plan for two goals that
share most of their work:

- **Doom's music as the game played it.** Today it is recognisable, not
  faithful.
- **A MIDI synthesizer for the whole system**, usable by any program in
  either subsystem, and by Win32 programs through `winmm`.

## The short version

- **One library, still `libsxmidi`, still neutral.** It stays in-process: no
  daemon, nothing in the kernel. Synthesis is policy and belongs in userland
  next to the program that wants the music.
- **The engine is split from the file player.** An engine takes events (note
  on and off, program, controllers, pitch bend) and renders frames. The SMF
  player becomes one client of the engine; Doom's MUS sequencer and
  `winmm`'s MIDI streams become others.
- **Output grows a second format.** Signed 16-bit stereo, the format of
  `sxnaudio.h` and the device, next to today's unsigned 8-bit mono. Stereo
  is what makes pan possible.
- **What is Doom's stays in the port.** The way DMX sequenced MUS onto the
  chip is the game's behaviour and goes in the port's overlay. The chip
  voice, being useful to anything with an OPL bank, goes in the library.
- **Fidelity is measured before it is chased** (phase M0), against a
  reference recording that never enters the repository.

## What exists today

| Piece | Where | What it gives |
|---|---|---|
| SMF parser | `sx_midi_song_create`, `sx_midi_song_create_with_bank` | type 0 and 1, running status, tempo map, tracks merged by tick |
| Two-operator FM voice | `sxmidi.c` | OPL2-like parameters from a `GENMIDI` bank: waveforms, multiplier, KSL/KSR, per-operator ADSR, tremolo, vibrato, feedback, FM or additive |
| Families and drum kit | `sxmidi.c` | the fallback without a bank: 16 subtractive timbres, 7 drum shapes |
| Rendering | `sx_midi_song_render`, `sx_midi_song_render_all` | mono u8 at any rate, by blocks or whole, with loop |
| Library | `/lib/libsxmidi.so.0.4`, `savanxp/midi.h` | neutral ([SHARED_LIBRARIES.md](../../kernel/SHARED_LIBRARIES.md)): POSIX and SUN programs can both link it; `sunlibtest` already opens it from SUN |
| Consumer | `ports/doomgeneric/overlay/doomgeneric_savanxp_audio.c` | MUS → `mus2mid` → SMF → library, one chunk per frame |
| Checks | `sxmidi-test`, `sxmidi-fm-test`, `doom_mus_test`, `doom-music-smoke` | see [MIDI.md](../../media/MIDI.md#verification) |

What is missing, by who asks for it:

- **Any program that generates music** has no way to send events; it must
  build an SMF in memory first.
- **A SUN program** gets u8 mono and must convert it before
  `sxnaudio.h`, which takes s16 stereo. No SUN program uses the library.
- **Win32** has no `midiOut*`, `midiStream*` or MCI sequencer. The Space
  Cadet Pinball profile ([WIN32_PINBALL_PROFILE.md](../../userland/WIN32_PINBALL_PROFILE.md))
  needs one of the last two for its music and runs silent of music without
  them.
- **The Sound panel** has no MIDI group because there is nothing to choose
  ([SOUND.md](../../media/SOUND.md)).

## Decisions

### In-process, no MIDI service

Windows routes MIDI through a mapper because there were hardware synths to
share. SavanXP has one software synth that costs a few percent of a core,
and `audiod` already mixes every program's PCM. Each program runs its own
engine and sends PCM like any other stream. A shared service is reconsidered
only if something needs one engine across processes (a hardware MIDI port,
for example); see "Later".

### The engine is the API; files are a client

The engine takes events with a sample offset inside the block being
rendered, so a caller that schedules ahead (a stream with timestamps, a
sequencer) keeps notes on their exact sample, as the file player does now.
The engine owns voices, banks and channel state; it does not know about
ticks, tempo or files. The file player keeps the tick clock and the tempo
map. The current `sx_midi_song_*` calls stay, unchanged in behaviour, on top
of the new player: parity only grows, and Doom keeps building against them
until M3.

### Banks are pluggable and belong to the engine instance

Today a bank belongs to the song. With the split it belongs to the engine
instance: no global state, two engines in one program may use different
banks. The families stay the fallback, settled inside the library as they
are now.

### The chip in the library, DMX in the port

Two things stand between today's output and Doom's music, and they belong
to different places:

- **The OPL voice.** The current voice is an approximation of the chip's
  phase modulation. A closer one (the chip's envelope generator, its
  waveform tables, its output resolution) serves any caller with an OPL
  bank, so it goes in the library.
- **The sequencing.** The game's sound library drove a chip with nine
  two-operator channels, with its own rules for allocating and stealing them,
  for volume and for double-voice instruments. The current path converts MUS
  to MIDI and plays it on a generic 32-voice engine, so those rules are not
  followed. They are Doom's, so they go in the port's overlay, which reads
  MUS events and drives the engine directly.

Which of the two weighs more is not known; M0 finds out.

### Written here, or adopted

The default is the one the JPEG decoder followed: written in the tree from a
reference, tested piece by piece on the host. If M0 shows the chip voice
must be register-accurate and that is too large to write, adopting an
existing OPL emulator is a decision recorded here and in
[THIRD_PARTY_PROVENANCE.md](../../third-party/THIRD_PARTY_PROVENANCE.md)
under [THIRD_PARTY_ADOPTION.md](../../third-party/THIRD_PARTY_ADOPTION.md),
with its licence verified, not a quiet vendoring.

### Fixed point stays

No `double`, no `libm`, nothing from the executable but the memory
functions. The engine renders inside a program's audio loop and under TCG;
the current library's cost figures in [MIDI.md](../../media/MIDI.md) are the
budget, and a phase that makes rendering slower says by how much.

## Phases

### M0 — Measure the gap with Doom

- Record a reference of a few tracks (`D_E1M1` first) as the game played them
  through an OPL2, on the user's machine. The recording and the game data it
  comes from never enter the repository, like the XP captures.
- Render the same tracks with today's library and compare: note onsets,
  how many notes sound at once against the chip's nine channels, envelope
  shapes of a few instruments, overall loudness.
- Write down which differences come from sequencing and which from the
  voice, and reorder M3's two halves by that.

**Done when** this page has the comparison and the order of M3.

### M1 — Split engine and file player, same output

- Separate `sxmidi.c` into the engine (voices, banks, channels) and the SMF
  player (parser, tick clock, tempo map) behind an internal interface.
- No change in output: before the split, the host test records hashes of the
  PCM rendered for its synthetic songs with and without a bank; after it, the
  same calls render bit-identical PCM.

**Done when** `sxmidi-test`, `sxmidi-fm-test` and `doom_mus_test` pass
unchanged, the hashes match, and `doom-music-smoke` passes.

### M2 — Public engine API and stereo output

- Publish the engine in `savanxp/midi.h`: create and destroy, load a bank,
  send an event at a sample offset, render a block, reset (all notes off).
- Render to s16 stereo as well as u8 mono; honour pan (CC10). Which other
  controllers are honoured today is listed at the start of this phase, and
  the ones a General MIDI file commonly uses are added in it.
- Host tests drive the engine by events: a note at offset N starts at
  sample N, pan moves energy between channels, reset silences every voice.

**Done when** the engine API has its host tests and the file player and Doom
still pass M1's checks.

### M3 — Doom as it played

The order of the two halves comes from M0.

- **Voice:** the closer OPL voice in the library, selected with the bank.
  Host tests check it against values taken from the chip's documented
  behaviour (envelope steps, waveform shapes), not against a recording.
- **Sequencing:** the port's overlay reads MUS and drives the engine with
  nine channels and the game's allocation rules, instead of `mus2mid`.
  `doom_mus_test` asserts the voice count never exceeds nine and that
  `D_E1M1` still renders loud when a WAD is present.
- `doom-music-smoke` keeps passing; the log line says which path played.

**Done when** the M0 comparison, run again, shows the differences it found
closed or explained.

### M4 — The first SUN consumer

- A SUN program plays music through the engine and `sxnaudio.h`, in s16
  stereo with no conversion of its own. Which program is decided at the
  start of the phase: Media Player opening `.mid` files (it is POSIX today,
  so moving it to SUN is its own commit first), or a SUN game that needs
  music.
- A `nativetest` assertion links the library from SUN, renders a note into
  an s16 block and checks it is not silent.
- `.mid` gets an icon and an Open association if the consumer is a player.

**Done when** the program plays a `.mid` (or its music) on the desktop and the
assertion passes.

### M5 — `winmm` MIDI

- `midiOut*` (short messages and reset), `midiStream*` with its callback, and
  the MCI sequencer (`MCI_OPEN`, play, stop, `MM_MCINOTIFY`) over the engine,
  in the SSW process, sending PCM through the same path as `waveOut`.
- Consumer: the Pinball profile if it is the one chosen after winfile;
  otherwise a Win32 test program in the tree, like `win32-hello`.
- A `win32-*` scenario plays a short MIDI through each of the two paths and
  asserts on the log that it reached the engine and finished.

**Done when** the scenario passes and the Win32 document lists the calls.

### M6 — The Sound panel's MIDI group

Only if there is something to choose by then (more than one bank, for
example). Otherwise this phase closes by writing in
[SOUND.md](../../media/SOUND.md) why the group is still absent.

## Later

- **A General MIDI bank of samples** (a soundfont and a sampler), with its
  provenance and size decided; until then the families are the GM fallback.
- **Reverb and chorus** (CC91 and CC93).
- **Hardware MIDI**: a USB MIDI class driver, input and output ports, and
  then the question of a shared service.
- **The Linux subsystem**: ALSA sequencer or raw MIDI, if a port asks for it.
