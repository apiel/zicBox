# TribeRack

A drum rack for zicStudio: nine drums from the FM-1 "TRIBE" firmware's TR-808
(8W8) and TR-909 (9W9) engines, in one engine with 32 pots and its own 9-row
sequencer. No kick: zicStudio has the Kick engines.

| row | drum | engine | pots |
|---|---|---|---|
| SN8 | snare | 808 | Tone, Snappy, Tune, Decay |
| SN9 | snare | 909 | Tune, Tone, Snappy, Decay |
| CP | clap | 909 | Tune, Tail, Drive, Level |
| CH | closed hat | 909 (sampled) | Hat Tune, Hat Level (shared with OH), CH Decay |
| OH | open hat | 909 (sampled) | Hat Tune, Hat Level (shared with CH), OH Decay |
| TOM | high tom / conga | 808 | Tune, Decay, Sound, Level |
| RIM | rim / claves | 808 | Tune, Decay, Sound, Level |
| CB | cowbell | 808 | Tune, Decay, Level, Drive |
| CY | cymbal | 808 | Tune, Decay, Level, Drive |

The closed hat chokes the open hat. The pots are four cards of two knob rows
(SNARES, CLAP & HATS, TOM & RIM, COWBELL & CYMBAL); `Sound` switches tom/conga
and rim/claves.

- `audio/engines/TribeRack.h` — the engine
- `audio/engines/tribe/` — the firmware's drum DSP, vendored as is (C99, GPL-3.0;
  8W8 by Charles Vestal and contributors, rim shot from Yoshinosuke Horiuchi's
  sc808 (MIT), 9W9 by Charles Vestal from ER-99 by Matthew Cieplak). Built as C
  by the makefiles.
- `core/TribeRackPanel.h` — the 32-pot panel model
- `emu/TribeRackSequencer.h` — the 9-row sequencer (one pattern length for all rows)

Hits are sample accurate: the studio renders the rack in segments between two
hits. Defaults are balanced between rows, then gained up into a soft clip so the rack sits with the Kick / Acid / Fm4 engines.

```sh
make -C studio/zicStudioTribeRack test
```
