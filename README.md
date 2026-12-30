# Papercade

Retro game player for the Seeed Studio reTerminal Sticky (ESP32-S3, 800 x 480
e-paper touch screen). It is a port and extension of
[InkBoy](https://github.com/kuslota/InkBoy) by kuslota.

## What it plays

| System | Files |
| --- | --- |
| Game Boy | `.gb` |
| Game Boy Color (shown in greys) | `.gbc` |
| Game Gear | `.gg` |
| NES | `.nes` |
| Super Nintendo (no Super FX, SA-1, S-DD1 or SPC7110 games) | `.sfc`, `.smc` |

No commercial games are included. Use only games you have the right to use.
The free puzzle game [Big2Small](roms/README.md) is included as a sample.

## Features

- About 8 to 13 screen updates per second, with a custom e-paper waveform
- On-screen buttons and the three side buttons
- Add games from a phone over Wi-Fi with a QR code
- Games, saves, checkpoints and screenshots on the microSD card

> [!WARNING]
> The custom waveform drives the panel in a way the maker does not document.
> It may cause lasting image marks or damage. Use at your own risk.

## Build and flash

Needs [ESP-IDF 5.4](https://docs.espressif.com/projects/esp-idf/en/v5.4/esp32s3/get-started/).

```sh
. ~/esp/esp-idf/export.sh
idf.py build
idf.py -p PORT flash
```

Flashing replaces the firmware on the device. To be able to go back, save it first:

```sh
python -m esptool --chip esp32s3 -p PORT read_flash 0 0x2000000 factory-backup.bin
```

## Add games

Copy files to the `roms` folder of a FAT32 microSD card, or choose
**ADD GAMES** on the device and scan the QR code.

## Folders

| Folder | What is in it |
| --- | --- |
| `main` | Menus, game sessions, saves, settings, Wi-Fi upload |
| `components/esp32-gameboy` | The game cores |
| `components/ssd1681_fast` | Fast screen drawing |
| `components/seeed_epaper` | Panel driver |
| `components/game_audio` | Sound |
| `docs` | Engineering notes and screen tuning |
| `tools` | Tests (`tools/run_tests.sh`) and font/bitmap generators |

## Licence

The InkBoy code is MIT, see [LICENSE](LICENSE). Other parts keep their own
terms, see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Note:

- The Super Nintendo core (Snes9x) is for **non-commercial use only**.
- `components/seeed_epaper` came without a licence file.
