# Sticky Boy — making the e-ink screen fast

How the Sticky's 3.97" e-ink screen (SSD1677 controller, 800×480) went from
about 1.4 to about 10–12 picture updates per second while playing, what was
tried, what failed, and how to tune it.

All numbers were measured on the real Sticky during a Street Fighter II fight,
using the log line `DISPLAY_RATE` (updates per second, every 5 s) and
`EPD_PARTIAL` (time the screen is busy per update).

## Result

| | Start | Now |
| --- | --- | --- |
| Screen busy per update | 614 ms | ~40 ms |
| Whole update (prepare + send + screen) | ~720 ms | ~50–70 ms |
| Updates per second in a fight | ~1.4 | **~10–12** |

The game itself always ran at full Game Boy speed (60 frames/s); only the
number of pictures the screen shows changed.

## What each step did

| # | Change | Screen busy | Updates/s | Kept? |
| --- | --- | --- | --- | --- |
| 0 | Stock partial update (power on, read temperature, load built-in waveform, update, power off; `0x22=0xFF`) | 614 ms | ~1.4 | — |
| 1 | Stay powered between updates (`0xFC`) | 474 ms | | yes (menus) |
| 2 | Also reuse the loaded built-in waveform (`0xCC`) | 470 ms | ~1.8 | yes (menus) |
| 3 | Pretend a warmer/colder panel (`0x1A`) | no gain ≥25 °C, slower when colder | | no |
| 4 | **Custom black/white waveform** (volatile `0x32`), 6 frames per phase | 201 ms | ~2.7 | yes |
| 5 | Build the picture directly in the controller's byte order and send it straight to the chip (skips the library's per-pixel conversion and mirroring) | 201 ms | ~3.6 | yes |
| 6 | Skip the power-on step when already powered (`0x0C`) | 120 ms → 80 ms (4 frames) | ~6 | yes |
| 7 | Shorter pulses, 3 → 1 frame per phase | 60 → 20 ms | ~9–10 | 2 frames chosen (see below) |
| 8 | Turn off per-update debug logging (6 lines per update over a 115200-baud cable cost ~50 ms) | | ~11–12 | yes |
| 9 | Grab pictures on a 60 Hz beat instead of 30 Hz (less waiting for the next slot) | | small gain | yes |
| 10 | Send only the changed box and keep the controller's "old" memory in sync after each update | | ~14.6 | **no — ghosting** |

### Chosen settings

- **Games:** custom waveform, **2 frames per phase** (≈40 ms busy).
  1 frame was faster (20 ms) but blacks looked faded during real play.
- **Menus:** the screen's own built-in waveform, kept powered (level 2).
  Menus don't need speed, so they use the safest option.
- After ~0.75 s with no change, the high-voltage part of the screen is switched
  off. The first update after a pause costs ~80 ms extra.

## Safety

- Only the **timing table** of the waveform is replaced, with the volatile
  command `0x32`. Nothing is ever written to the controller's permanent memory
  (`0x30` is never sent).
- The screen's own **voltages, VCOM and gate settings stay as the factory
  loaded them**: the first update after power-up always runs the stock
  waveform, which loads them, and only then the custom table is written.
- A full refresh (entering or leaving a game) loads the stock waveform again,
  which also cleans any ghosting.
- Every change was checked by eye on the device before being kept.

## Lessons

- **Ghosting from "send only what changed" (step 10).** In a simulation of the
  controller it was pixel-perfect, but on the real screen old frames stayed
  visible on top of new ones. The controller does not behave like "only drive
  pixels where old ≠ new memory" when the old memory is rewritten after an
  update. Sending the whole game area with old picture → `0x26` and new
  picture → `0x24` before every update is correct, so that is what runs.
- **Shortest pulse looks fine in a still picture but faded in motion.** Judge
  contrast while playing, not on a paused frame.
- **Debug logging can be the bottleneck.** At 115200 baud each log line costs
  ~9 ms; per-frame logs halved the update rate.

## Custom waveform format (SSD1677, 105 bytes via `0x32`)

```
bytes   0–49  VS: 5 LUTs (LUT0..LUT3, VCOM) × 10 groups, 1 byte per group,
              4 phases × 2 bits: 00 = 0 V, 01 = VSH1 (towards black), 10 = VSL (towards white)
bytes  50–99  timing: 10 groups × (TPA, TPB, TPC, TPD, repeat)
bytes 100–104 frame rate (0x8F, as FreeInk/Papyrix use on SSD1677)
pixel index = old (RAM 0x26) << 1 | new (RAM 0x24), 1 = white
```

Sticky Boy's table: LUT1 (black → white) = `0xAA` (VSL ×4 phases),
LUT2 (white → black) = `0x55` (VSH1 ×4 phases), everything else 0, group 0
timing = N frames per phase. Busy time ≈ 4 × N × ~5 ms.

Code: `components/ssd1681_fast/ssd1677_sticky.c` (driver copy, swapped in at
runtime) and `components/ssd1681_fast/ssd1677_compat.c` (picture building and
the direct upload path).

## Tuning live over USB

In a serial terminal at 115200 baud, these commands change settings until the next restart:

| Command | Effect |
| --- | --- |
| `rc epd 0`…`4` | 0 stock, 1 stay powered, 2 + reuse waveform, 3 + forced temperature, 4 custom waveform |
| `rc lutn N` | custom waveform frames per phase (default 2) |
| `rc touch N` | extra touch-up frames for unchanged pixels (default 0) |
| `rc clean N` | every N updates, one stock update to clean ghosting (default 0 = off) |
| `rc shade 0/1` | original speckled greys / smooth fine greys (default 0) |
| `rc light N`, `rc dark N`, `rc cluster 0/1` | grey levels for smooth greys |
| `rc verbose 0/1` | per-update debug logs (default off; costs ~50 ms per update) |

To make a setting permanent, change its default in the source and run
`idf.py build flash`.

## Picture options that were tried

- **Smooth fine greys** (each Game Boy shade drawn as a fine dot pattern on the
  full-resolution grid). Smoother, but looked too light even after darkening;
  the original 3×3-block greys were preferred. Still available with `rc shade 1`.

## Trail work, 17 Oct 2026

Goal: remove the faded trail behind moving sprites without losing speed.

| Try | Result on glass |
|---|---|
| Longer pushes for every pixel (lutn 4/8/20) | Shadow stays — the trail is not too little push |
| Extra push only for pixels turning white (`white 3`, top-up `ww 3`) | Worse |
| VCOM −0.2 V + rails ±17 V + top-up together | Grey blotchy screen; VCOM is the likely cause. Never change VCOM again |
| InkBoy measured pushes (4 short pushes per change) | Built, ~16 updates/s, not judged (code restored) |
| Factory waveform | Clean, but ~2 updates/s |
| **Windowed upload** (send only changed rows) | Kept. ~68 → ~56 ms per update, ~13 → ~15 updates/s, no ghosting |
| **Wiggle** (1 back-and-forth frame pair before the push) | Kept. No trail on dark/patterned backgrounds; faint trail remains on white. ~12 updates/s |
| Wiggle away-first vs toward-first | Away-first chosen as default |

Windowed upload rule: the controller keeps the previous picture in its old RAM (0x26) only for the rows the last update changed, so each update must send the union of this update's rows and the previous update's rows. Any full redraw by the library resets this (`win_valid = false`).

Defaults now: `lut_frames 2`, wiggle 1 pair × 1 frame, away-first, windowed upload on.

Live commands: `rc win 0/1`, `rc wig 0..4` (pairs, 0 = off), `rc wigf 1..4` (frames per half), `rc wiga 0/1` (away-first).

Open: faint trail on white backgrounds.

Fixed (not display): ADD GAMES used to show WIFI ERROR after playing a game. The display's working memory (~25 KB of internal RAM) is now freed before Wi-Fi starts (`screen_release_memory()`, rebuilt on the next draw), and `start_http` refuses to call `httpd_start` without enough internal RAM, because a failed start keeps port 80 until restart.
