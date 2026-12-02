# zicStudio

One desktop window that hosts ten tracks of the zicBox instrument family:

- **Kick** (`Kick32v5`) · **Acid** (`Acid32`) · **Fm4** · **TribeRack** (808 / 909 drum rack)
- every track can pick its own engine, and keeps its own panel state, sequencer
  and mixer strip
- one shared transport (play/stop, BPM) drives every sequencer in lockstep
- a fixed left sidebar with a master strip, the track list (volume, mute/solo,
  engine) and the transport
- every track holds 32 **clips**: a clip is the engine, its 32 knobs and its sequencer pattern
- one master FX bus (delay + reverb) fed by the per-track sends
- one project file remembers all of it, including the window position

## Rendering

The UI keeps the original zicStudio look, but is a software renderer built on
the repo `draw` library:

- everything is drawn into a CPU framebuffer (`draw/draw.h`), then uploaded as a
  single SFML texture and blitted once per frame — no OpenGL draw calls, no
  thousands of sprites, no text meshes
- static regions (sidebar, cards, sequencer) are redrawn only when dirty; moving
  overlays (meters, playhead, tape) restore a cached copy before drawing
- the live engine visual and spectrum update at half rate, the playhead and
  meters at the full rate
- frames are skipped entirely when nothing is animating: the app idles at ~2 fps
  and runs at 30 fps only while the transport plays

The framebuffer is `ZIC_SCREEN_BUFFER_W` x `ZIC_SCREEN_BUFFER_H` (default
8192 x 4096, 128 MB) so ultrawide and 4K windows fit. On a small machine build
with a smaller buffer:

```sh
make -C studio/zicStudio build_zic SCREEN_BUFFER_W=2048 SCREEN_BUFFER_H=2048
```

## Build and run

```sh
make -C studio/zicStudio build_zic
make -C studio/zicStudio run
```

The app needs ALSA and SFML. Audio goes to the default ALSA device. To run the
UI without a sound device:

```sh
ZIC_SILENT=1 ./studio/zicStudio/emu/build/x86/zic
```

## Layout

The window is drawn 1:1 in real pixels and reflows with the window size (the
window size is re-checked every frame, so dragging the border continuously
re-lays out the UI):

- a fixed **sidebar** on the left: system/CPU card with per-core load, clock,
  tape/FX row, master bus, the ten track strips and the transport
- a live **engine visual** on top: the 600 ms kick hit scope, the Acid tape and
  waveform, or the FM algorithm diagram, plus a live spectrum
- four **cards** in the middle, each with eight knobs (2 rows x 4), grouped into
  sub-sections with coloured pills and a preview curve in the header. In a wide
  window they sit side by side; in a narrow one they fold into a 2 x 2 grid.
- the **sequencer** is pinned to the bottom.

The visual band also carries the rolling 30 second **output tape**: an envelope
of the selected track output that fills while the transport runs and freezes on
stop.

## Clips

The bar at the bottom shows the 32 clips of the selected track. The live state of a
track is always its active clip; your edits are saved into it when you leave it.

- click a used clip — launch it (while playing it starts at the end of the pattern,
  outlined in amber until then; when stopped it loads at once)
- click an empty slot — create a clip there as a copy of the current state
- right click a clip — menu:
  - **Rename** — type a name, Enter to confirm
  - **Loop | Next | Go** — what happens once the clip has played its repeats: stay,
    play the next used clip (wrapping), or go to a chosen clip
  - **Go to clip** `- n +` — target clip (greyed unless *Go*); steps through used clips
  - **Repeat** `- xN +` — times the pattern plays before the follow action (greyed on *Loop*)
  - the `-`/`+` rows also respond to the mouse wheel
  - **Delete** (not the active clip)
- a clip with a follow action shows `x4 >` (repeats) or `>7` (go to clip 7) on its cell

Known limit: switching to a clip with another engine cuts the old engine's tail.

## Controls

**Sidebar**

- click a track row — select it
- drag the volume bar (or scroll over the row) — track volume
- `M` / `S` — mute / solo (when any track is soloed, non-soloed tracks are silent)
- click the **cog** next to a track's engine to pick Kick / Acid / Fm4
- the engine name is shown under the track number
- `PLAY` / `STOP` and the BPM stepper are pinned to the bottom
  (shift = ±10 BPM)
- the **master strip** shows master volume and output level; click it to open the
  dedicated master view, or scroll over it to set master volume
- the CPU card shows process usage, fps, system load, RAM, per-core bars and the
  clock; click the card to open the detailed CPU monitor (per-core grid +
  per-thread list; click outside or press `Esc` to close)

**Sequencer**

- Kick is a 4×16 pad grid; Acid and Fm4 are piano rolls
- click a step — toggle it (piano rolls add the note at the clicked row)
- drag across the grid — paint notes
- right click — clear the step
- wheel over a Kick pad — note offset; over a piano roll — velocity, or scroll
  the visible octave when not over a note
- shift+click an existing piano-roll note — toggle accent
- the five strips above the grid edit the selected step: each click steps NOTE /
  LEN / VEL up (shift = down), SLIDE / ACC toggle; the wheel does the same
- `-` / `+` under `TR` — transpose (shift = ±12, wheel over the box works too)
- `16` / `32` — pattern length for Acid and Fm4
- `CLEAR` — clear the whole pattern

**TribeRack sequencer** — nine rows (SN8, SN9, CP, CH, OH, TOM, RIM, CB, CY), one
drum each, all as long as the pattern (`16` / `32` / `64`, no polymeter)

- click a cell — toggle a hit (you hear it); drag along a row to paint
- right click, or shift+click — accent (an empty cell becomes an accented hit)
- wheel over a hit — velocity (the bar height of the cell)
- click a row label — play that drum; right click it — mute the row
- keys `Q W E R T Y U I O` play the nine rows, and so do the live pads above

**Instrument panel**

- four cards of eight knobs (2 rows x 4), matching the engine's parameter order
- sub-sections are labelled with the engine's group names (AMP, PITCH DROP,
  FILTER, ...) and coloured with the card accent
- each card header has a small preview curve driven by the current parameters
- drag vertically to change a value, wheel for fine steps
- right click — reset the knob to its default
- the label and value are shown under each knob
- click the live visual to audition a kick note

**Keyboard**

- `Space` / `P` / `Enter` — play / stop
- `1` … `8` — select track
- `M` — toggle the master view
- `Esc` — close the monitor, otherwise quit

With a piano-roll track selected, `Tab` switches the 16/32 page, `Up` / `Down`
transpose the selected step and `Left` / `Right` change its length.

## Project file

`$XDG_CONFIG_HOME/zicStudio/state.txt` (or `~/.config/zicStudio/state.txt`).
Saved every second while running and on exit. It stores BPM, master volume,
master FX values, window geometry, per-track
engine / volume / pan / mute / solo / sends, every panel parameter and every
sequencer step (note, velocity, accent, slide, length, pattern length and
transpose).

The loader is backward compatible with the first `zicStudio` state files.

## Verification

```sh
make -C studio/zicStudio test          # offline DSP + sequencer + FX harness (+ TribeRack)
make -C studio/zicStudio screenshots   # renders 4 engines + narrow layout headlessly
```

Screenshots are written to `studio/zicStudio/emu/build/screenshots/` and the
target fails if a capture is empty. The render target runs with `ZIC_SILENT=1`
so it does not need an audio device.

Other environment variables:

- `ZIC_SCREENSHOT=/path.png` — render one frame and exit
- `ZIC_DEMO=1` — start playing with the factory patterns (used with screenshots)
- `ZIC_TRACK=N` — pre-select track N
- `ZIC_NARROW=1` — force the stacked narrow layout
- `ZIC_MASTER=1` — open the master view (used for screenshots)
- `ZIC_ENGINE_MENU=N` — open the engine picker for track N (used for screenshots)
- `ZIC_MONITOR=1` — open the system monitor modal (used for screenshots)
