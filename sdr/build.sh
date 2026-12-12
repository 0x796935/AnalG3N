#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

fsize() { wc -c < "$1" | tr -d ' '; }

AARCH64_CC="${AARCH64_CC:-}"
if [ -z "$AARCH64_CC" ]; then
    if command -v aarch64-linux-android28-clang >/dev/null 2>&1; then
        AARCH64_CC="aarch64-linux-android28-clang"
    elif [ "$(uname -s)" = "Darwin" ] && ls "$HOME"/Library/Android/sdk/ndk/*/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android28-clang >/dev/null 2>&1; then
        AARCH64_CC="$(ls -d "$HOME"/Library/Android/sdk/ndk/*/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android28-clang | tail -n 1)"
    elif command -v clang >/dev/null 2>&1; then
        AARCH64_CC="clang --target=aarch64-linux-gnu"
    fi
fi

CFLAGS="-mcpu=cortex-m7 -mthumb -Os -ffreestanding -fno-builtin -nostdlib -Wall -Wextra"

arm-none-eabi-gcc $CFLAGS -T s2_sdr.ld s2_sdr_agent.c -o s2_sdr_agent.elf
arm-none-eabi-objcopy -O binary s2_sdr_agent.elf s2_sdr_agent.bin
echo "Built s2_sdr_agent.bin ($(fsize s2_sdr_agent.bin) bytes)"

arm-none-eabi-gcc $CFLAGS -T s2_ap_hook.ld s2_ap_hook.c -o s2_ap_hook.elf
arm-none-eabi-objcopy -O binary s2_ap_hook.elf s2_ap_hook.bin
echo "Built s2_ap_hook.bin ($(fsize s2_ap_hook.bin) bytes)"

# Check entry symbol is exact 0x00051000
arm-none-eabi-nm s2_ap_hook.elf | grep -E "odji_omc_hook|odji_sdr_task|__bss"

arm-none-eabi-gcc $CFLAGS -DTARGET_G3_1400 -T s2_ap_hook.ld s2_ap_hook.c -o s2_ap_hook_g3.elf
arm-none-eabi-objcopy -O binary s2_ap_hook_g3.elf s2_ap_hook_g3.bin
echo "Built s2_ap_hook_g3.bin ($(fsize s2_ap_hook_g3.bin) bytes)"

arm-none-eabi-nm s2_ap_hook_g3.elf | grep -E "odji_omc_hook|odji_sdr_task|__bss"

arm-none-eabi-gcc $CFLAGS -fno-stack-protector -T s2_cp_hook.ld s2_cp_hook.c -o s2_cp_hook_g3.elf
arm-none-eabi-objcopy -O binary s2_cp_hook_g3.elf s2_cp_hook_g3.bin
cp_sz="$(fsize s2_cp_hook_g3.bin)"
echo "Built s2_cp_hook_g3.bin (${cp_sz} bytes)"
if [ "$cp_sz" -gt 6912 ]; then
    echo "ERROR: s2_cp_hook_g3.bin (${cp_sz}B) exceeds 6912 B CP ITCM hole (0x6e500..0x6ffff)!" >&2
    exit 1
fi
arm-none-eabi-nm s2_cp_hook_g3.elf | grep -E "cp_hook_idle|__cp_bss" | tee /dev/stderr | grep -q "^0006e500 T cp_hook_idle"

# Cross-compile freestanding static aarch64 USB 3.0 client & SDR daemon for N3/G3 E3T Linux
if [ -n "$AARCH64_CC" ]; then
    AARCH64_FLAGS="-mcpu=cortex-a53 -O2 -Wall -Wextra -fno-stack-protector -nostdlib -nostdinc -fno-builtin -static -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096"
    if [ -f s2_usb3_ctl.c ]; then
        $AARCH64_CC $AARCH64_FLAGS -o s2_usb3_ctl s2_usb3_ctl.c
        echo "Built s2_usb3_ctl ($(fsize s2_usb3_ctl) bytes)"
    fi
    if [ -f s2_sdr_daemon.c ]; then
        $AARCH64_CC -mcpu=cortex-a53 -mno-outline-atomics -O3 -Wall -Wextra -fno-stack-protector -ffreestanding -fno-builtin -nostdlib -static -Wl,--build-id=none -Wl,-z,noseparate-code -Wl,-z,max-page-size=4096 -o s2_sdr_daemon s2_sdr_daemon.c cvbs/cvbs.c cvbs/cvbs_sync.c cvbs/cvbs_line.c cvbs/cvbs_field.c cvbs/cvbs_yuv.c
        echo "Built s2_sdr_daemon ($(fsize s2_sdr_daemon) bytes)"
    fi
    # FAST preset radio front end: tinkerglass's receive hook + cleaner (sdr/tg, AGPL-3.0-or-later, see tg/NOTICE)
    TGBIN="$(dirname "$AARCH64_CC")"
    if [ -f tg/tg_radio_main.c ] && [ -x "$TGBIN/ld.lld" ]; then
        (cd tg && $AARCH64_CC -mcpu=cortex-a53 -O3 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -fPIE -pie -I. \
            -o ../s2_tg_radio tg_radio_main.c load.c radio.c pair.c mrc4.c iqlp.c offset.c -lm -ldl)
        "$TGBIN/llvm-strip" s2_tg_radio
        echo "Built s2_tg_radio ($(fsize s2_tg_radio) bytes)"
        TGCC="$TGBIN/clang"; [ -x "$TGCC" ] || TGCC="$(ls "$TGBIN"/clang-[0-9]* | head -n 1)"
        "$TGCC" --target=armv7em-none-eabi -mcpu=cortex-m7 -mthumb -mfloat-abi=soft -O2 -ffreestanding -fno-builtin \
            -std=gnu11 -Wall -Wextra -Werror -c -o tg_radio_hook.o tg/hook/hook.c
        "$TGBIN/ld.lld" -T tg/hook/hook.ld -o tg_radio_hook.elf tg_radio_hook.o
        "$TGBIN/llvm-objcopy" -O binary tg_radio_hook.elf tg_radio_hook.bin
        [ "$(fsize tg_radio_hook.bin)" -le 24576 ] || { echo "ERROR: tg_radio_hook.bin over 24 KiB" >&2; exit 1; }
        echo "Built tg_radio_hook.bin ($(fsize tg_radio_hook.bin) bytes)"
        cc -O2 -I tg -o tg/test_tg_clean tg/test_tg_clean.c tg/mrc4.c tg/iqlp.c tg/pair.c tg/offset.c -lm 2>/dev/null && ./tg/test_tg_clean | tail -n 1
    fi
fi

if [ -f dvr_mjpeg.h ] && [ -f test_dvr_mjpeg.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_dvr_mjpeg.c -o /tmp/test_dvr_mjpeg_build
    /tmp/test_dvr_mjpeg_build
    rm -f /tmp/test_dvr_mjpeg_build
fi

# composite decoder: synthetic ground truth (levels, chroma gain/hue, position, parity, holes, motion)
if command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra cvbs/test_cvbs.c cvbs/cvbs.c cvbs/cvbs_sync.c cvbs/cvbs_line.c cvbs/cvbs_field.c cvbs/cvbs_yuv.c -lm -o /tmp/test_cvbs_build
    /tmp/test_cvbs_build
    rm -f /tmp/test_cvbs_build
fi

if [ -f analog_routes.c ] && [ -f test_analog_routes.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra analog_routes.c test_analog_routes.c -o /tmp/test_analog_routes_build
    /tmp/test_analog_routes_build
    rm -f /tmp/test_analog_routes_build
fi

if [ -f fm_s8_ap.h ] && [ -f test_fm_s8_ap.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_fm_s8_ap.c -lm -o /tmp/test_fm_s8_ap_build
    /tmp/test_fm_s8_ap_build
    rm -f /tmp/test_fm_s8_ap_build
fi

if [ -f test_canvas_resolution.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra -I../mods/mods/sdr-view test_canvas_resolution.c -o /tmp/test_canvas_resolution_build
    /tmp/test_canvas_resolution_build
    rm -f /tmp/test_canvas_resolution_build
fi

if [ -f sdr_command_reader.h ] && [ -f test_sdr_command_reader.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_sdr_command_reader.c -o /tmp/test_sdr_command_reader_build
    /tmp/test_sdr_command_reader_build
    rm -f /tmp/test_sdr_command_reader_build
fi

if [ -f sdr_gain.h ] && [ -f test_sdr_gain.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_sdr_gain.c -o /tmp/test_sdr_gain_build
    /tmp/test_sdr_gain_build
    rm -f /tmp/test_sdr_gain_build
fi

if [ -f s2_dcf.h ] && [ -f test_dcf.c ] && command -v gcc >/dev/null 2>&1; then
    gcc -O2 -Wall -Wextra test_dcf.c -lm -o /tmp/test_dcf_build
    /tmp/test_dcf_build
    rm -f /tmp/test_dcf_build
fi


if [ -f die-usb/build.sh ] && [ -n "$AARCH64_CC" ]; then
    AARCH64_CC="$AARCH64_CC" sh die-usb/build.sh
fi

if [ -f odji_boot.c ] && [ -n "$AARCH64_CC" ]; then
    $AARCH64_CC -mcpu=cortex-a53 -Os -Wall -Wextra -fPIC -ffreestanding -nostdlib -fno-builtin -fno-stack-protector -shared -Wl,-soname,libodji_boot.so -Wl,--build-id=none -Wl,-z,max-page-size=4096 -o libodji_boot.so odji_boot.c
    echo "Built libodji_boot.so ($(fsize libodji_boot.so) bytes)"
fi
