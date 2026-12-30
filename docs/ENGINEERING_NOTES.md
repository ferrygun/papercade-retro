# Papercade (Sticky Boy) — engineering notes

How the screen, game speed (fps), memory and storage were handled on the reTerminal Sticky, what was measured, what was tried and dropped, and where everything lives in the code.

Written 27 Oct 2026 for future reference. All numbers were measured on the real device unless a line says otherwise.

---

## Contents

1. [The hardware in one page](#1-the-hardware-in-one-page)
2. [Two different speeds](#2-two-different-speeds-game-speed-vs-screen-speed)
3. [The screen](#3-the-screen)
4. [Game speed (fps)](#4-game-speed-fps)
5. [Memory](#5-memory)
6. [Storage and sizes](#6-storage-and-sizes)
7. [Things that were tried and dropped](#7-things-that-were-tried-and-dropped)
8. [How to measure: log lines and live commands](#8-how-to-measure-log-lines-and-live-commands)
9. [Build and flash](#9-build-and-flash)
10. [Open issues](#10-open-issues)
11. [Rules learned the hard way](#11-rules-learned-the-hard-way)
12. [Quick reference](#12-quick-reference)

---

## 1. The hardware in one page

| Part | What it is | Why it matters |
|---|---|---|
| Chip | ESP32-S3, 2 cores at 240 MHz | One core runs the emulator, the other runs the screen |
| Fast memory (internal RAM) | about 512 KB on the chip, much less free at run time | Small and precious. Wi-Fi, the memory card and the hottest emulator code all compete for it |
| Big memory (PSRAM) | 8 MB, octal, 80 MHz | Holds game files, emulator state, pictures. Slower than internal RAM |
| Flash | 32 MB, used in QIO mode at 80 MHz | Holds the firmware and the Sticky's own storage. Only the first 16 MB is used (addressing above that is not guaranteed on this board) |
| Screen | 3.97″ e-ink, 800 × 480, SSD1677 controller | Slow by nature, the main limit on smoothness |
| Touch | GT911 multitouch | Several fingers at once, e.g. direction + A |
| Buttons | 3 physical buttons on the side | Menu navigation, A, hold to save and go Home |
| Memory card | microSD over SPI. CS GPIO8, MISO 12, SCK 13, MOSI 14, **GPIO10 switches the card's power** | **Shares the SPI bus with the screen**, which drives many of the storage decisions |
| Sound | ES8311 codec | Used through the `game_audio` component |
| Clock | PCF8563 real-time clock (I²C 0x51) | |
| USB-C | CH343P USB-to-serial chip only | No USB host is possible, so USB controllers can't be used. Plugging the cable in restarts the Sticky |
| Wireless | Wi-Fi 2.4 GHz | Used to add games |

---

## 2. Two different speeds: game speed vs screen speed

These are separate and need separate fixes.

1. **Game speed** is how many frames per second the emulator calculates. If it's below the console's real rate (about 60 fps), the game runs in slow motion.
2. **Screen speed** is how many times per second the e-ink panel actually changes its picture. It decides how smooth the game *looks*.

The game can run at full speed while the screen shows only some frames. That's normal on e-ink. The aim is: **game at 100%, screen as fast as the panel allows, and every picture shown is the newest one**.

---

## 3. The screen

### 3.1 Why e-ink is slow

Each pixel holds charged black and white particles in fluid. Writing a new picture into the controller's memory does nothing by itself. A **waveform** (a timed list of voltages) pushes the particles, and that takes time. The factory partial update keeps the panel busy for about 614 ms, which gives about 1.4 pictures per second.

### 3.2 Result

| | Start | Now |
|---|---|---|
| Screen busy per update | 614 ms | ~40 ms |
| Whole update (build picture + send + panel) | ~720 ms | ~50–70 ms |
| Pictures per second in a fight | ~1.4 | ~10–12 |
| NES (Contra) | | up to ~12 /s |
| SNES Super Mario Kart | 4.9 /s | 8.7–10 /s |
| Game Boy | | 11–13 /s (the panel's limit) |

### 3.3 The steps, in order

Measured during a Street Fighter II fight with `DISPLAY_RATE` and `EPD_PARTIAL`.

| # | Change | Panel busy | Pictures/s | Kept? |
|---|---|---|---|---|
| 0 | Factory partial update (power on, read temperature, load waveform, update, power off; command `0x22=0xFF`) | 614 ms | ~1.4 | — |
| 1 | Keep the panel powered between updates (`0xFC`) | 474 ms | | yes, for menus |
| 2 | Also reuse the already-loaded factory waveform (`0xCC`) | 470 ms | ~1.8 | yes, for menus |
| 3 | Pretend a different panel temperature (`0x1A`) | no gain at ≥25 °C, slower when colder | | no |
| 4 | **Own black/white waveform** (volatile command `0x32`), 6 frames per phase | 201 ms | ~2.7 | yes |
| 5 | Build the picture directly in the controller's byte order and send it straight to the chip, skipping the library's per-pixel conversion and mirroring | 201 ms | ~3.6 | yes |
| 6 | Skip the power-on step when already powered (`0x0C`) | 120 → 80 ms | ~6 | yes |
| 7 | Shorter pulses, 3 → 1 frame per phase | 60 → 20 ms | ~9–10 | **2 frames chosen** |
| 8 | Turn off per-update debug logging (each log line costs ~9 ms over the 115200-baud cable) | | ~11–12 | yes |
| 9 | Grab pictures on a 60 Hz beat instead of 30 Hz | | small gain | yes |
| 10 | Send only the changed box and rewrite the controller's "old picture" memory after each update | | ~14.6 | **no, it ghosted** |
| 11 | **Windowed upload**: send only the rows that changed, plus the rows the previous update changed | 68 → 56 ms per update | ~13 → ~15 | yes |
| 12 | **Wiggle**: one quick back-and-forth frame pair before the push, "away first" | | ~12 | yes, cleans trails on dark backgrounds |
| 13 | **Draw on request**: the screen asks the emulator for a picture just as it starts a refresh | | | yes, no wasted pictures |
| 14 | **Overlapped refresh**: while the panel is busy refreshing, the code already builds the next picture instead of waiting | | Mario Kart 4.9 → 8.7–10 | yes |

### 3.4 The settings in use now

- **Games:** own waveform, **2 frames per phase** (about 40 ms busy). 1 frame was faster (20 ms) but blacks looked faded while playing.
- **Menus:** the panel's own factory waveform, kept powered (level 2). Menus don't need speed, so they use the safest option.
- **Idle:** after about 0.75 s with no change, the high voltage is switched off. The first update after a pause costs about 80 ms extra.
- **Windowed upload on.** The rule: the controller only keeps the previous picture in its "old" memory (`0x26`) for the rows the last update changed, so every update must send *this* update's rows **plus** the previous update's rows. Any full redraw resets this (`win_valid = false`).
- **Wiggle:** 1 pair × 1 frame, away-first.
- **SPI to the screen:** 20 MHz, the SSD1677's write limit. It halved upload time compared with before.

### 3.5 How the custom waveform works (SSD1677, 105 bytes via `0x32`)

```
bytes   0–49  voltages: 5 tables (LUT0..LUT3, VCOM) × 10 groups, 1 byte per group,
              4 phases × 2 bits: 00 = 0 V, 01 = VSH1 (towards black), 10 = VSL (towards white)
bytes  50–99  timing: 10 groups × (TPA, TPB, TPC, TPD, repeat)
bytes 100–104 frame rate (0x8F)
pixel index = old picture (RAM 0x26) << 1 | new picture (RAM 0x24), 1 = white
```

Papercade's table: LUT1 (black → white) = `0xAA` (VSL × 4 phases), LUT2 (white → black) = `0x55` (VSH1 × 4 phases), everything else 0. Group 0 timing = N frames per phase. **Busy time ≈ 4 × N × ~5 ms**, so N = 2 gives about 40 ms.

### 3.6 Panel safety rules

- Only the **timing table** is replaced, with the volatile command `0x32`. Nothing is ever written to the controller's permanent memory. **`0x30` is never sent.**
- The panel's **voltages, VCOM and gate settings stay as the factory loaded them.** The first update after power-up always runs the factory waveform, which loads them, and only then is the custom table written.
- A full refresh (entering or leaving a game) loads the factory waveform again, which also cleans ghosting.
- **Never change VCOM again.** A test with VCOM −0.2 V plus ±17 V rails made the screen grey and blotchy.

### 3.7 How each system is laid out on the 800 × 480 panel

| System | Picture |
|---|---|
| Game Boy / Game Boy Color | 160 × 144, shown 3×, with the touch controls drawn underneath. Colour games are shown as greys (SETTINGS → GBC LIGHT) |
| Game Gear | Same 160 × 144 output path (own Mode 4 video chip code) |
| NES | 256 wide stretched to 480, with 8 overscan lines cropped at the top and bottom |
| SNES | Uses the same 256 × 240 path as NES; the 224 visible lines sit in rows 8–231 |

Greys are drawn as fixed **3 × 3 dot patterns** (the original "speckled" greys). Smooth fine greys exist (`rc shade 1`) but looked too light, so they're off.

SNES colour is converted with a **lookup table** (RGB565 → brightness) instead of being calculated per pixel. SETTINGS → SNES PICTURE offers contrast AUTO / NORMAL and brightness 0–16.

### 3.8 Code

- `components/ssd1681_fast/ssd1677_sticky.c` — the driver copy that is swapped in at run time; waveform, power levels, wiggle. `lut_frames = 2` is set here.
- `components/ssd1681_fast/ssd1677_compat.c` — picture building, windowed upload, the direct upload path, overlapped refresh, picture requests.
- `main/fast_display.c` — dithering and the drive counters.
- Full history: `docs/DISPLAY_TUNING.md`.

---

## 4. Game speed (fps)

### 4.1 Where each system stands

| System | Game speed | Notes |
|---|---|---|
| Game Boy / Color | 100% | Was never the problem |
| Game Gear | 100% | z80 core by superzazu (MIT) + own video code |
| NES | 100% in tested games | agnes core (MIT), heavily changed |
| SNES: Street Fighter II, Mortal Kombat II | **100% (60 fps)**, about a third of the CPU spare | Snes9x 2005, Retro-Go port |
| SNES: Super Mario Kart | ~85% (~50 fps) | Uses the DSP-1 maths chip + Mode 7, much heavier |
| SNES: Super FX, SA-1, S-DD1, SPC7110 games | Not supported | Rejected on load |

PAL games are detected and run at 50 Hz.

### 4.2 How SNES went from 12 to 60 fps

| Step | Change | SNES fps |
|---|---|---|
| Start | Straight compile of Snes9x 2005 | 12 |
| 1 | **Flash link: DIO 40 MHz → QIO 80 MHz** (2 wires → 4 wires, double the clock). One setting in `sdkconfig`, about 4× faster code fetching. It sped up **every** system | 30 |
| 2 | **Hottest code moved into internal RAM** (linker fragment `components/esp32-gameboy/snes_iram.lf`): `APUExecute`, `S9xMainLoop`, `S9xDoHBlankProcessing`, `S9xGetByte/SetByte/GetWord/SetWord`, about 23 KB. Code in flash runs through a 16 KB cache and stalls on every miss | 46 |
| 3 | **Colour lookup table** instead of per-pixel maths | |
| 4 | **Don't draw frames the screen will never show.** The emulator still runs every frame (so the speed is right) but only draws a picture when the screen asks for one | **60** |

Settings that matter: `CONFIG_ESPTOOLPY_FLASHMODE_QIO=y`, `CONFIG_ESPTOOLPY_FLASHFREQ_80M=y`, `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`, `CONFIG_COMPILER_OPTIMIZATION_PERF=y`, `CONFIG_FREERTOS_HZ=1000`.

### 4.3 NES speed work

- **Scanline picture chip:** an event-based `ppu_run` with an exact sprite-0 dot, instead of drawing dot by dot.
- **Fast PRG page pointers:** reading the game's code memory through page pointers instead of a mapper lookup every time.
- **Catch-up before register access:** the picture chip is brought up to date before the game reads or writes its registers. This fixed Kart Fighter.
- **Mappers:** 0, 1, 2, 3, 4, 7, 66, and 206 treated as 4. DiskDude header cleanup, all unofficial CPU opcodes.
- **Pictures:** 3 frames per push to the screen.

### 4.4 How a picture travels (NES/SNES)

1. The screen starts a refresh and calls `picture_request()`.
2. On its next frame, the emulator draws a picture and publishes it (`nes_count++`).
3. The screen only updates when that counter changes, and picks the picture up in its next scan (`nes_seen = *nes_count`).
4. While the panel is busy, the next picture is already being built (overlapped refresh).

A published picture waits about 50–80 ms before the screen picks it up. Trying to shorten that wait made things worse (see section 7).

### 4.5 Speed controls

- `rc snes every N` — fallback picture interval.
- `rc snes apu 0/1` — sound CPU on/off, for testing.
- `SNES_PROF` log line every 300 frames: draw/skip/publish time, frames drawn.

---

## 5. Memory

### 5.1 The two kinds of memory

- **Internal RAM** is fast, small and the real battleground. Wi-Fi, the memory card driver, task stacks, DMA buffers and the hottest emulator code all need it.
- **PSRAM** (8 MB) is big but slower, and some hardware (DMA, some Wi-Fi buffers) can't use it.

By default, small requests (under about 16 KB) go to internal RAM first, and large ones go to PSRAM. That's why many small buffers can quietly eat internal RAM.

### 5.2 Who uses internal RAM, measured

| User | Cost | What was done |
|---|---|---|
| Screen dithering counters (`drive_counters`) | ~25 KB | In internal RAM when it fits, else PSRAM |
| Hot SNES code | ~23 KB | Kept in internal RAM on purpose, worth it for speed |
| Snes9x small buffers | many small pieces | `SNES_RESERVE_KB 24`: while Snes9x sets up, 24 KB of internal RAM is held back so its small buffers land in PSRAM, then released (log `SNES_RAM_KEPT`) |
| Wi-Fi | **needs ~70 KB free to start** (worked at 81 KB, failed at 59 KB) | See 5.4 |
| Memory card mount | needs some internal RAM | If it can't mount for lack of memory, GAMES saves and closes the loaded game, then lists again (`PLAYER_UNLOAD_FOR_CARD`) |

### 5.4 Making Wi-Fi start after playing a game

Wi-Fi start used to fail with `ESP_ERR_NO_MEM` after a big game (it needed 6 receive buffers and got 5). Four things fixed it:

1. **Close the game first if memory is short:** `game_session_unload_if_short(75000)` saves and unloads the game if less than 75 KB is free (`PLAYER_UNLOAD_FOR_WIFI`).
2. **Free the screen's working memory:** `screen_release_memory()` frees ~25 KB; it's rebuilt on the next draw.
3. **Smaller Wi-Fi buffer set,** in `sdkconfig.defaults`:

   | Setting | Value |
   |---|---|
   | `ESP_WIFI_STATIC_RX_BUFFER_NUM` | 4 |
   | `ESP_WIFI_DYNAMIC_RX_BUFFER_NUM` | 16 |
   | `ESP_WIFI_STATIC_TX_BUFFER_NUM` | 6 |
   | `ESP_WIFI_CACHE_TX_BUFFER_NUM` | 16 |
   | `ESP_WIFI_RX_BA_WIN` | 4 |
   | `ESP_WIFI_MGMT_SBUF_NUM` | 16 |
   | `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` | y (Wi-Fi/network buffers may use PSRAM) |

   Dynamic TX buffers are **not allowed** together with `SPIRAM_TRY_ALLOCATE_WIFI_LWIP`.
4. **Web server before Wi-Fi,** and `start_http` refuses to start without enough internal RAM, because a failed start keeps port 80 busy until restart.

Verified: Wi-Fi started three times in a row, a 2 MB upload took about 17 s, and ADD GAMES worked straight after Super Mario Kart.

### 5.5 PSRAM budget

- The game file is loaded into PSRAM, and the SNES core uses that buffer in place (+64 KB + 512 spare) instead of copying it.
- Street Fighter II (2.6 MB) leaves about **770 KB of PSRAM** free, so **4 MB SNES games may not fit**.
- `S9xDeinitDSP` was added because DSP state leaked on every game load.
- Checkpoints are run-length packed (format "SNZ1", checked before use; old raw ones still load). An SF II checkpoint is about 248 KB.

---

## 6. Storage and sizes

### 6.1 Flash layout (`partitions.csv`, "layout 2")

| Name | Type | Start | Size | Purpose |
|---|---|---|---|---|
| nvs | data/nvs | 0x9000 | 24 KB | Settings (`gamepad`), home Wi-Fi (`home_wifi`) |
| phy_init | data/phy | 0xF000 | 4 KB | Radio calibration |
| otadata | data/ota | 0x10000 | 8 KB | Which firmware slot to boot |
| ota_0 | app | 0x20000 | 3 MB | Firmware slot A |
| ota_1 | app | 0x320000 | 3 MB | Firmware slot B (for updates over Wi-Fi) |
| storage | data/fat | 0x620000 | 0x9E0000 (~9.9 MB) | The Sticky's own storage: covers, odd files, fallback when no card is in |

- Everything ends below **16 MiB** on purpose.

### 6.2 Firmware size

- Current build: **`sticky_boy.bin` = 0x19BDD0 bytes (about 1.6 MB)**, which is 46% free in a 3 MB slot.
- The 3 MB slots were made big enough for the four cores. Keep an eye on this when adding features: a build above 3 MB won't fit.

### 6.3 Everything lives on the memory card

Card folders: `roms`, `saves`, `states` (checkpoints), `covers`, `screenshots`.

- **Reading:** saves and covers are read **card first**, with the Sticky's own storage (`/games/...`) as a fallback.
- **Writing during play:** the in-game save is written to the Sticky's own storage, because the card shares the screen's SPI bus. A `<save>.new` marker means "not yet on the card", and it makes the Sticky copy win on load.
- **When leaving a game,** going to sleep, or opening ADD GAMES, `game_session_ensure_saved` → `game_storage_save_to_card` copies the save to the card.
- **SETTINGS → COPY TO CARD** copies all Sticky files to the card (same-size files skipped, nothing deleted).
- A game on both is listed once (the card copy).
- The save worker task has a 6144-byte stack.

### 6.4 Card settings

| Setting | Value | Why |
|---|---|---|
| Bus speed | **20 MHz** | 40 MHz was refused by the card on this shared bus |
| Open files at once | 3 | Saves internal RAM |
| Cluster size (normal mount) | 16 KB | |
| Format | FAT32, 32 KB clusters (SETTINGS → FORMAT MEMORY CARD) | Creates the `roms` folder |
| Card power | GPIO10, with a 50 ms settle after switching on | |
| MISO pull-up | on | Needed for the card |
| Bus retry | If the screen just released the bus, wait 20 ms and mount again (`SD_RETRY_BUS`) | |

### 6.5 Upload limits (ADD GAMES)

- Largest game file: **4 MB + 512 bytes** (SNES files can carry a 512-byte copier header).
- Files are checked (size, header checksum), then go straight to the card's `roms` folder.
- With home Wi-Fi saved, the Sticky joins it and shows one QR code. Otherwise it makes its own hotspot (`192.168.4.1`).

---

## 7. Things that were tried and dropped

| Idea | Result | Why it was dropped |
|---|---|---|
| Send only the changed box + rewrite "old" memory | 14.6 /s | Ghosting on real glass (it was perfect in simulation) |
| 1 frame per phase | 20 ms busy | Faded blacks in motion |
| Longer pushes for every pixel (4/8/20 frames) | | Trails stayed; the trail isn't "too little push" |
| Extra push for pixels turning white | | Worse |
| VCOM −0.2 V + ±17 V rails + top-up | | Grey blotches. **Never touch VCOM** |
| Fake panel temperature | | No gain at room temperature, slower when cold |
| Smooth fine greys | | Too light |
| Memory card at 40 MHz | | Refused by the card |
| NES core (agnes) in internal RAM | | No measurable gain |
| NES `ppu_run` skip fast path | Contra stopped drawing and hung | Reverted; source restored from backup |
| SNES "draw as late as possible" self-tuning | Screen 10 → 5 /s | The delay kept growing to its 150 ms cap; reverted |

---

## 8. How to measure: log lines and live commands

### Log lines (serial, 115200 baud)

| Line | Meaning |
|---|---|
| `DISPLAY_RATE,updates_per_s_x10,…,avg_ms,…` | Screen pictures per second (×10), every 5 s |
| `EPD_PARTIAL` | How long the panel is busy per update |
| `UPDATE_SPLIT`, `UPDATE_UPLOAD`, `EPD_OVERLAP` | Time spent building, sending and overlapping |
| `SNES_PROF,draw_us,…,frames,…,drawn,…` | SNES timing every 300 frames |
| `MEM_MARK,<where>,internal_free,…,largest,…` | Free internal RAM at key points |
| `PLAYER_UNLOAD_FOR_WIFI`, `PLAYER_UNLOAD_FOR_CARD` | A game was closed to free memory |
| `UPLOAD_START/READY/STOPPED` | ADD GAMES and Wi-Fi memory |

### Live commands (until the next restart)

| Command | Effect |
|---|---|
| `rc epd 0…4` | 0 factory, 1 stay powered, 2 + reuse waveform, 3 + forced temperature, 4 custom waveform |
| `rc lutn N` | Custom waveform frames per phase (default 2) |
| `rc touch N` | Extra touch-up frames for unchanged pixels (default 0) |
| `rc clean N` | Every N updates, one factory update to clean ghosting (0 = off) |
| `rc shade 0/1` | Speckled greys / smooth greys |
| `rc win 0/1` | Windowed upload off/on |
| `rc wig 0…4`, `rc wigf 1…4`, `rc wiga 0/1` | Wiggle pairs, frames per half, away-first |
| `rc verbose 0/1` | Per-update debug logs (costs ~50 ms per update) |
| `rc snes every N`, `rc snes apu 0/1` | SNES picture interval, sound CPU |
| `rc nesshot`, `rc nesrom` | NES debug |

To make a setting permanent, change its default in the source and rebuild.

---

## 9. Build and flash

ESP-IDF 5.4. See the README. Changing `sdkconfig` means a full rebuild.

---

## 10. Open issues

- Faint trail behind moving sprites on white backgrounds.
- 4 MB SNES games may not fit in PSRAM next to the emulator.
- Low-battery shutdown hasn't been tested.
- `components/seeed_epaper` has no licence file.

---

## 11. Rules learned the hard way

1. **Measure, change one thing, measure again.** Use only fresh log numbers from the newest session; mixing old and new sessions once made a gain look bigger than it was.
2. **One change per install, with a save point first.** Two big changes at once (the NES fast path) broke Contra and cost a restore.
3. **Never flash while a game is open or paused.** A paused game isn't saved. Check the log and QUIT TO HOME first.
4. **Judge the screen while playing, not on a still frame.** Contrast and trails look different in motion.
5. **Simulation isn't the panel.** The ghosting fix was perfect in simulation and wrong on glass.
6. **Logging can be the bottleneck.** At 115200 baud a log line costs ~9 ms.
7. **Any self-tuning loop needs a limit and a check that it's actually helping.**
8. **Internal RAM decides what can run together.** Check `MEM_MARK` before adding anything that lives in internal RAM.
9. **Never touch VCOM, never send `0x30`.**
10. **Plugging the USB cable in restarts the Sticky,** so anything kept only in RAM (like battery readings) is lost.

---

## 12. Quick reference

| Thing | Value |
|---|---|
| Chip / speed | ESP32-S3, 240 MHz, 2 cores |
| Flash mode | QIO 80 MHz, 32 MB (first 16 MB used) |
| PSRAM | 8 MB octal 80 MHz |
| Screen | SSD1677, 800 × 480, SPI 20 MHz |
| Game waveform | Custom, 2 frames/phase, ~40 ms busy |
| Pictures per second | GB 11–13, NES up to 12, SNES 8–12 |
| SNES game speed | 60 fps (SF II), ~50 fps (Mario Kart) |
| Hot SNES code in internal RAM | ~23 KB (`snes_iram.lf`) |
| Wi-Fi needs | ~70 KB free internal RAM |
| Firmware size | 0x19BDD0 (1.6 MB), 46% free of 3 MB |
| Own storage | ~9.9 MB FAT at 0x620000 |
| Card | FAT32, SPI 20 MHz, power on GPIO10 |
| Largest upload | 4 MB + 512 bytes |
