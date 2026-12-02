# RG-808 / RG-SMP shared core

The single branch holds the sample-agnostic drum-machine core together with
every machine definition, app shell, assets and port packaging. Machines are
selected at build/configure time (`RG_MACHINE` / Docker `MACHINE`), not by
checkout.

**Release 1.2 (2026-12-02):** adds the USB-MIDI OUT master path (emitter,
usbfs write, OFF/MASTER mode) on top of the 1.1 core.
**Release 1.1 (2026-11-27):** this shared core backs RG-SMP 1.1 and RG-808 1.1
(the 1.0 release from 2026-11-15 remains tagged). The 1.1 core adds the MIDI
engine and USB-MIDI input, per-track pitch and pattern-wide slice cuts.

## Layout

```
src/core/          engine, sequencer, patterns, songs, FX, punch-in FX,
                   MIDI clock + USB-MIDI input, canvas
src/machines/808/  TRACKS table, kit sample families, KIT page, 808 app shell
src/machines/smp/  track slots, sample bank/browser, SMP app shell
assets/wav/        tracked 808 kit; sampler/user packs live in ignored subdirs
```

The machine seam is `src/core/machine.h`:

- identity and pattern magic
- track table (`TRACKS`, `N_TRACKS`)
- engine init and sample resolution
- pattern/song sample metadata (`KIT` vs `SMP` lines)
- default snapshot setup

The core engine plays `sample_data[]` pointers. It no longer calls the 808 kit
loader directly. `PatternSnapshot` carries both `kit[]` (808) and
`sample_path[]` (SMP); each machine resolves the one it uses.

## Build both machines

```powershell
cmake -S . -B build-808 -G Ninja -DRG_MACHINE=808
cmake --build build-808

cmake -S . -B build-smp -G Ninja -DRG_MACHINE=smp
cmake --build build-smp
```

`rg808.exe` is the target name for both; the build directory selects the
machine. The 808 build defaults to `assets/wav`; the SMP build uses the same
root and can be pointed elsewhere with `--assets` or `RG808_ASSETS`.

## Workflow (single branch)

- Core changes happen in `src/core/` (direct on the branch, or on a topic
  branch merged back in). A core change is only done when **both** machines
  build and pass their suites.
- Never fix a core problem inside `src/machines/<machine>/`; if a fix is
  generic, it goes to `src/core/` and both machines pick it up on the next
  build.
- Machine-specific changes stay inside `src/machines/<machine>/` plus that
  machine's `port/<port>/` packaging.
- A new machine (e.g. RD-707) is a new `src/machines/<name>/` shell, a new
  `port/<name>/` packaging dir and a `MACHINE`/`RG_MACHINE` case in
  `tools/portmaster-build/build.sh` + `CMakeLists.txt` — not a new branch.
- Tag releases (`v1.1`, ...) on the single branch; the pre-consolidation
  history is archived in the `archive/core` and `archive/sampler-1.1` tags.

## Tests

Both machines keep their existing suites (`tools/test-*.ps1`). Core
changes must pass the 808 suites and the SMP sampler suite (`tools/test-machines.ps1`
runs both). Bounce parity
against the pre-split 808 build is the guard against machine assumptions
creeping back into the core.

Core-specific checks:

- `--test-swing` / `tools/test-swing.ps1`: the grid LED follows the swung hit.
- `--test-pattern` / `tools/test-pattern.ps1`: main-menu save writes only the
  active slot; library SAVE HERE writes the cursor slot and switches to it;
  selecting an empty slot creates a clean pattern and switches to it.
- `--test-levels` / `tools/test-levels.ps1`: ghost/weak/regular/accent gain
  ordering, the VLV sidecar round-trip, and the hold-A modal state machine.
- `--test-midi` / `tools/test-midi.ps1`: the MIDI engine (below) driven by a
  synthetic clock stream, in both shells.

## MIDI clock (v1.1 P4)

`src/core/midi.c` is the engine-first half of MIDI in: a byte-stream parser
(running status, sysex-safe, system real-time anywhere), a clock -> BPM lock,
and the transport. The device input (usbfs reader) lands with P5 and feeds
`midi_feed()`; nothing in the app reads hardware yet.

- **Parser:** channel messages keep running status; `0xF8` clock, `0xFA`
  start, `0xFB` continue and `0xFC` stop are handled anywhere (also inside
  sysex dumps and multi-byte messages); `0xF2` song position sets the start
  position in 16ths (MIDI beats), pending until the next start/continue.
- **Tempo lock:** the gap between clocks (24 per quarter) is smoothed by 0.25
  per clock, so the lock tracks the master within a couple of clocks and
  re-seeds after a stall. The measured `bpm_x100` feeds the engine tempo (FX
  delay sync, tempo header).
- **External-clock mode:** `engine_midi_attach()` points the engine at a
  `MidiClock`. The master then supplies tempo and transport, while **our**
  pattern length and song chain stay ours: every 6th timing clock is one of
  our 16th-step boundaries and fires sample-accurately at the clock's
  timestamp; start/continue position our grid at the pending song position
  (step = position % length, or walked through the song chain by per-bar
  lengths); stop keeps the position so continue-without-SPP resumes. Phase
  keeps counting while stopped, so a local play press against a running
  master lands on the master's 16ths. Punch-in quantization uses clocked
  boundaries exactly like the internal clock. Exports (`--bounce`, song WAV)
  never attach a clock and render on the internal one.
- **Threading:** the input thread pushes timestamped events into an SPSC ring
  (C11 atomics on the indices; clocks never fill the last slots, so a stalled
  consumer cannot bury a START). The audio callback drains it per buffer.

## USB-MIDI device input (v1.1 P5)

`src/core/usbmidi.c` is the app-side half: a Linux usbfs reader that owns the
device side of what `tools/device/usbmidi_probe.py` proved on the T-8.- **Reader thread** (pthread, guarded to Linux; other builds are a clean
  no-op and the app stays on the internal clock): scans
  `/sys/bus/usb/devices` for any interface with subclass 0x03 (generic class
  01 and Roland vendor class ff both count), claims it with
  `USBDEVFS_CLAIMINTERFACE` and drains its bulk IN endpoint with
  `USBDEVFS_BULK`. Nothing else is claimed - no audio interface, no iso.
- **Attach window is the whole game:** a master whose IN pipe nobody drains
  fills its buffer and gives up (the T-8's "two clocks then silence"). The
  reader polls every 150 ms, so a plug is claimed within a fraction of a
  second of enumeration; reads time out after 200 ms, so an unplug is noticed
  and the rescan starts at once.
- **Feed:** 4-byte USB-MIDI event packets are expanded to a MIDI byte stream
  and pushed into `midi_feed()` timestamped on the engine's sample clock
  (a torn 64-bit `total_pos` read on 32-bit builds is clamped).
- **Song mode + USB-MIDI:** while the app is on the song page (song not
  empty) the song is **armed** for the external transport (`engine_song_arm`),
  so the master's START plays the chain instead of the live pattern. A looping
  song repeats until STOP; a non-looping one runs out and stands by (the song
  re-arms silently for the next START). STOP keeps the position, CONTINUE
  resumes, SPP jumps into the chain - all through the same external-clock
  scheduler the pattern uses. Leaving song mode hands the transport back to
  the live pattern once playback is idle; the `SONG` header chip lights only
  while audio actually runs.
- **App wiring:** both shells create the `MidiClock`, attach it and toggle
  `eng.ext_clock` with `usbmidi_attached()` each frame - master tempo and
  transport while a device is there, internal clock when not. While the clock
  drives the engine the header hides our tempo (it carries the master's
  measured value and shows a red `MIDI` chip instead); the tempo the user had
  before the sync is restored on detach, and the tempo editor's left/right
  steps the hundredths (`up/down` = 0.5, `L/R` = 0.01, `X/Y` = 5) so any
  leftover value is reachable. A tempo-synced delay is bypassed outright in
  external-clock
  mode - the master's measured tempo wobbles with the lock and so would the
  delay time; the setting stays and returns (with a cleared line) on detach.
  Exports never attach a clock.
- **Checks:** `--test-usbmidi` / `tools/test-usbmidi.ps1` cover descriptor
  parsing, endpoint selection in both T-8 personalities, packet expansion and
  the feed-through into the P4 clock; the usbfs reader itself was validated
  on the device with the probe (`logs/usbmidi_probe_5.txt`).

## USB-MIDI out - master mode (v1.2)

The mirror image of the IN path, same module (`src/core/usbmidi.c`), per the
feature spec (usb-midi-out-spec.md v1.2). The RG-808/RG-SMP stays the USB
host and drives a connected USB-MIDI device (Roland T-8/S-1 with sync
enabled, or a USB-MIDI gadget such as CardSynth) with timing clock and
transport; the Anbernic supplies VBUS to the slave over the same USB-C
cable.

- **Cadence (P1):** the emitter schedules 24 clocks per quarter on the wall
  clock in engine-frame units, anchored at the frame playback started. The
  interval for each clock comes from the tempo at that clock (a mid-play
  tempo change applies from the next clock - no catch-up burst), a Bresenham
  residue keeps fractional intervals exact (918.75 frames at 120 BPM), and
  each wall deadline derives from the absolute frame delta so rounding never
  accumulates. Tempo is clamped to the slave's 20-400 BPM window.
- **Transport (P1):** the play edge emits START then clock 0 (the slave
  fires its first step on the first clock after START); the stop edge - user
  stop or a non-looping song running out, both drop `eng.playing` - emits
  STOP once, then silence. Pattern changes, punch-ins and mutes cannot
  disturb the clock. SPP + CONTINUE on resume is a planned stretch, not yet
  implemented.
- **Wire (P2):** one emitter thread sleeps to the next deadline with
  `clock_nanosleep` and fine-polls the last ~1 ms (jitter budget), writing
  4-byte USB-MIDI event packets (`0x0F F8/FA/FB/FC 00 00`, SPP as
  `0x03 F2 lo hi`) over `USBDEVFS_BULK` on the OUT endpoint of the claimed
  interface. The fd is shared with the reader under a mutex with a
  generation counter: the reader detaches the emitter before close, a write
  in flight finishes, the next write sees detached and idles until
  (re)attach. Hard write errors are left to the reader's own read, which
  rescans; FA/FC retry once on transient errors, skipped clocks are
  tolerated by the slave's smoothing.
- **Mode gating (P3, FR4):** menu item `MIDI OUT: OFF/MASTER`, persisted in
  `conf/midiout.txt` (atomic write). MASTER keeps the engine on the internal
  clock regardless of what is attached - `midi_ext_clock()` gates the v1.1
  ext_clock block - while incoming MIDI is still parsed for diagnostics. OFF
  is byte-identical to v1.1. Attach/detach never toggles the mode.
- **UI (P4):** a red `MST` chip next to the tempo while the clock is on the
  wire (`usb.out.armed`); the `--mode mst` screenshot mode renders it.
- **Checks:** the P1 emitter is fully headless (`--test-usbmidi`): transport
  edges, exact cadence, tempo-change behavior, stall recovery,
  disable-mid-play, plus the packet builder and OUT-endpoint selection from
  P0. Device validation (Roland early test, then CardSynth acceptance per
  spec 5) is the P5 gate before a release.

## Step levels

The sequencer has four audible step levels:

| Level | Value | Gain |
|---|---:|---:|
| Ghost | 3 | 0.12 |
| Weak | 4 | 0.40 |
| Regular | 1 | 0.72 |
| Accented | 2 | 1.00 |

- A quick A tap keeps the old off -> regular -> accented cycle.
- Holding A for 500 ms opens the level modal; D-pad selects, A confirms,
  B cancels. The selection is auditioned as the cursor moves.
- On disk the existing 16-digit line stays 0/1/2. A `VLV <label> <16 digits>`
  sidecar carries the exact 0..4 values only for tracks that use ghost/weak.
  Older builds ignore `VLV` and play those steps as regular.

## Slice page (P3, pattern-wide cuts)

The slice page (L1+B) edits one **start/end pair per track**, in 0.01 % units -
every step of the pattern plays that slice, so programming a cut is a single
edit rather than one per step. Pitch stays per track (`PIT` lines) and is
independent of the cut.

- Pattern files carry `TRM <label> <start> <end>`; lines are written only for
  tracks that actually cut their sample. The legacy per-step format
  (`TRM <label> <16 starts> <16 ends>`) still loads and migrates to the first
  pair that cut the sample.
- On the page, left/right or A switch between START and END, up/down nudges
  (0.01 % per tap, accelerating while held), X hears the track's slice and B
  leaves. The waveform strip highlights the cut.

## Voice limits

- **RG-808:** `track_voice_limit = 0`; voice allocation uses the global-oldest
  policy across the 64-voice pool.
- **RG-SMP:** each track keeps up to **4** voices. This is the minimum needed
  for a 4x ratchet; a lower cap cuts the third/fourth hit and makes 3x/4x
  ratchets sound broken. Longer overlaps still use the global voice pool.

## Pattern library behavior

- Main menu **SAVE PATTERN** writes the editor to the active slot only.
- Library **SAVE HERE** writes the editor to the cursor slot and makes it
  active (save-as).
- Selecting an empty slot creates a clean pattern in that slot: notes and
  ratchets are cleared, but tempo, swing, length, FX, 808 kit variants and SMP
  sample paths are kept. The new slot becomes active and the app returns to the
  sequencer.
