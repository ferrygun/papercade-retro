set(core_srcs
    src/gb_core/gb_emulator.c
    src/gb_core/gb_video.c
    src/gb_core/vendor/minigb_apu/minigb_apu.c
    src/gg_core/gg_core.c
    src/gg_core/vendor/z80.c
    src/nes_core/nes_core.c
    src/nes_core/vendor/agnes.c)
# Super Nintendo: Snes9x 2005 (Retro-Go port), busy parts -O2, rarely used parts -Os.
set(snes_hot
    src/snes_core/vendor/cpu.c
    src/snes_core/vendor/cpuexec.c
    src/snes_core/vendor/cpuops.c
    src/snes_core/vendor/getset.c
    src/snes_core/vendor/globals.c
    src/snes_core/vendor/ppu.c
    src/snes_core/vendor/gfx.c
    src/snes_core/vendor/tile.c
    src/snes_core/vendor/clip.c
    src/snes_core/vendor/dma.c
    src/snes_core/vendor/spc700.c
    src/snes_core/vendor/apu.c
)
set(snes_cold
    src/snes_core/vendor/c4.c
    src/snes_core/vendor/c4emu.c
    src/snes_core/vendor/dsp.c
    src/snes_core/vendor/memmap.c
    src/snes_core/vendor/snapshot.c
    src/snes_core/vendor/srtc.c
    src/snes_core/vendor/obc1.c
    src/snes_core/vendor/soundux.c
)
set(srcs
    ${core_srcs}
    src/snes_core/snes_core.c
    ${snes_hot}
    ${snes_cold}
    src/storage/game_catalog.c
    src/storage/rom_file.c
    src/storage/save_file.c
    src/storage/state_file.c)
set(priv_requires heap esp_timer freertos)

if(CONFIG_SOC_USB_OTG_SUPPORTED AND CONFIG_GAMEBOY_USB_SERIAL_HOST)
    list(APPEND srcs src/controller/UsbSerialHost.cpp src/controller/UsbGamepad.cpp)
    if(IDF_VERSION_MAJOR GREATER_EQUAL 6)
        list(APPEND priv_requires espressif__usb esp_hal_usb)
    else()
        list(APPEND priv_requires usb hal)
    endif()
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS include src/gb_core src/gg_core src/gg_core/vendor src/nes_core src/nes_core/vendor src/snes_core src/snes_core/vendor src/storage src/controller
                       PRIV_INCLUDE_DIRS src
                       PRIV_REQUIRES ${priv_requires}
                       LDFRAGMENTS snes_iram.lf)

# Core is a header-embedded interpreter; keep optimization local to it.
target_compile_definitions(${COMPONENT_LIB} PRIVATE MINIGB_APU_AUDIO_FORMAT_S16SYS)
set_source_files_properties(${core_srcs} PROPERTIES COMPILE_OPTIONS
    "-O3;-Wno-error=unused-label;-fjump-tables;-ftree-switch-conversion")
# agnes (vendored NES core) is written for desktop compilers.
set_source_files_properties(src/nes_core/vendor/agnes.c PROPERTIES COMPILE_OPTIONS
    "-O3;-fjump-tables;-ftree-switch-conversion;-Wno-unused-function;-Wno-unused-variable;-Wno-sign-compare;-Wno-missing-field-initializers;-Wno-implicit-fallthrough;-Wno-unused-but-set-variable;-Wno-error")
# Snes9x is written for desktop compilers too.
set(snes_flags "-DRIGHTSHIFT_IS_SAR;-DNO_ZERO_LUT;-Wno-unused-function;-Wno-unused-variable;-Wno-unused-but-set-variable;-Wno-sign-compare;-Wno-missing-field-initializers;-Wno-implicit-fallthrough;-Wno-array-bounds;-Wno-pointer-sign;-Wno-char-subscripts;-Wno-parentheses;-Wno-unused-label;-Wno-error")
set_source_files_properties(${snes_hot} PROPERTIES COMPILE_OPTIONS "-O2;${snes_flags}")
set_source_files_properties(${snes_cold} PROPERTIES COMPILE_OPTIONS "-Os;${snes_flags}")
set_source_files_properties(src/snes_core/snes_core.c PROPERTIES COMPILE_OPTIONS "-O2;${snes_flags}")
