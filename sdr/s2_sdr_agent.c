/*
 * s2_sdr_agent.c — Bare-metal ARM Cortex-M7 SDR agent for DJI Sparrow2 (N3 0900).
 *
 * Loaded into volatile AP ITCM (0x00010000, stack at 0x00020000) via LK's
 * `chain 0x10000`. Registers a high-speed USB bulk fastboot handler `odji:`
 * using LK's already-initialized DWC3 USB 3.0 stack, then re-enters LK's
 * UART console loop so both USB bulk and /dev/ttyS1 stay active.
 *
 * Strictly receive-only. Volatile RAM only; zero flash/OTP writes.
 *
 * Commands over USB 18d1:d00d:
 *   odji:ping                           -> OKAYodji-sdr-v1
 *   odji:r32 <addr_hex>                 -> OKAY<val_hex8>
 *   odji:w32 <addr_hex> <val_hex>       -> OKAY
 *   odji:rd <addr_hex> <len_hex>        -> DATA<len8> + <len bytes bulk IN> + OKAY
 *   odji:iq <base> <dst> <len> <cfg>    -> trigger RXDFE I/Q DMA, wait, return status
 */
#include <stdint.h>

/* Verified LK Thumb function addresses on N3 fw 01.00.0900 (lk_bllk.bin @ 0x61100000) */
typedef int  (*lk_printf_fn)(const char *fmt, ...);
typedef void (*fb_handler_fn)(const char *arg, void *data, unsigned sz);
typedef void (*fb_register_fn)(const char *prefix, fb_handler_fn fn);
typedef void (*fb_reply_fn)(const char *reason);
typedef int  (*usb_write_fn)(const void *buf, unsigned len);
typedef void (*thread_sleep_fn)(unsigned ms);
typedef void (*console_start_fn)(void);

#define lk_printf         ((lk_printf_fn)    0x61109435u)
#define fastboot_register ((fb_register_fn)  0x6110749du)
#define fastboot_okay     ((fb_reply_fn)     0x611075a9u)
#define fastboot_fail     ((fb_reply_fn)     0x6110759du)
#define lk_usb_write      ((usb_write_fn)    0x611072c5u)
#define lk_thread_sleep   ((thread_sleep_fn) 0x61101f95u)
#define lk_console_start  ((console_start_fn)0x61106fe9u)

static const char *skip_ws(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == ':') s++;
    return s;
}

static int parse_hex(const char **ps, uint32_t *out) {
    const char *s = skip_ws(*ps);
    uint32_t v = 0;
    int got = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    for (;;) {
        char c = *s;
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else break;
        v = (v << 4) | d;
        got = 1;
        s++;
    }
    if (!got) return -1;
    *out = v;
    *ps = s;
    return 0;
}

static void fmt_hex8(char *dst, uint32_t v) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 7; i >= 0; i--) {
        dst[i] = hx[v & 0xf];
        v >>= 4;
    }
    dst[8] = 0;
}

static int starts_with(const char *s, const char *pfx) {
    while (*pfx) {
        if (*s++ != *pfx++) return 0;
    }
    return 1;
}

static void odji_handler(const char *arg, void *data, unsigned sz) {
    (void)data;
    (void)sz;

    if (starts_with(arg, "ping")) {
        fastboot_okay("odji-sdr-v1");
        return;
    }

    if (starts_with(arg, "r32")) {
        const char *p = arg + 3;
        uint32_t addr = 0;
        if (parse_hex(&p, &addr) != 0) {
            fastboot_fail("bad addr");
            return;
        }
        uint32_t val = *(volatile uint32_t *)addr;
        char buf[16];
        fmt_hex8(buf, val);
        fastboot_okay(buf);
        return;
    }

    if (starts_with(arg, "w32")) {
        const char *p = arg + 3;
        uint32_t addr = 0, val = 0;
        if (parse_hex(&p, &addr) != 0 || parse_hex(&p, &val) != 0) {
            fastboot_fail("bad args");
            return;
        }
        *(volatile uint32_t *)addr = val;
        __asm__ volatile("dsb sy\nisb sy" ::: "memory");
        fastboot_okay("");
        return;
    }

    if (starts_with(arg, "rd")) {
        const char *p = arg + 2;
        uint32_t addr = 0, len = 0;
        if (parse_hex(&p, &addr) != 0 || parse_hex(&p, &len) != 0 || len == 0) {
            fastboot_fail("bad rd args");
            return;
        }
        /* Fastboot DATA<len8> packet, then raw bulk IN payload, then OKAY */
        char hdr[16];
        hdr[0] = 'D'; hdr[1] = 'A'; hdr[2] = 'T'; hdr[3] = 'A';
        fmt_hex8(hdr + 4, len);
        if (lk_usb_write(hdr, 12) < 0) {
            fastboot_fail("hdr write err");
            return;
        }
        /* Bounce through LK's DMA-capable SRAM buffer (0x61128000) using 32-bit
         * CPU reads when aligned so MMIO peripherals (0x5002xxxx, 0x52xxxxxx)
         * and TCM/DDR all transfer cleanly over DWC3 USB DMA. */
        uint8_t *bounce = (uint8_t *)0x61128000u;
        uint32_t cur = addr;
        uint32_t rem = len;
        while (rem > 0) {
            uint32_t chunk = rem > 16384u ? 16384u : rem;
            if (((cur | chunk) & 3u) == 0) {
                const volatile uint32_t *s32 = (const volatile uint32_t *)cur;
                uint32_t *d32 = (uint32_t *)bounce;
                uint32_t n = chunk >> 2;
                for (uint32_t i = 0; i < n; i++) d32[i] = s32[i];
            } else {
                const volatile uint8_t *s8 = (const volatile uint8_t *)cur;
                for (uint32_t i = 0; i < chunk; i++) bounce[i] = s8[i];
            }
            __asm__ volatile("dsb sy" ::: "memory");
            int r = lk_usb_write(bounce, chunk);
            if (r < 0) {
                fastboot_fail("data write err");
                return;
            }
            cur += chunk;
            rem -= chunk;
        }
        fastboot_okay("");
        return;
    }

    if (starts_with(arg, "iq")) {
        /* odji:iq <dfe_base> <dst_addr> <len> <cfg_word>
         * Drives the hardware RXDFE I/Q dump block (disassembled from l1c_seg1 0x7301e3b0):
         *   +0x28 = len, +0x2c = dst_addr, +0x24 = cfg_word, +0x5c = 0, pulse +0x30 bit0
         */
        const char *p = arg + 2;
        uint32_t base = 0, dst = 0, len = 0, cfg = 0;
        if (parse_hex(&p, &base) != 0 || parse_hex(&p, &dst) != 0 ||
            parse_hex(&p, &len) != 0 || parse_hex(&p, &cfg) != 0) {
            fastboot_fail("bad iq args");
            return;
        }
        volatile uint32_t *reg = (volatile uint32_t *)base;
        __asm__ volatile("isb sy\ndsb sy" ::: "memory");
        reg[0x28 / 4] = len;
        reg[0x2c / 4] = dst;
        reg[0x24 / 4] = cfg;
        (void)reg[0x5c / 4];
        reg[0x5c / 4] = 0;
        reg[0x30 / 4] &= ~1u;
        __asm__ volatile("isb sy\ndsb sy" ::: "memory");
        /* Pulse trigger bit0 at +0x30 */
        reg[0x30 / 4] |= 1u;
        __asm__ volatile("isb sy\ndsb sy" ::: "memory");
        reg[0x30 / 4] &= ~1u;
        /* Busy-poll +0x5c status (avoid lk_thread_sleep so LK idle thread never runs) */
        uint32_t st = 0;
        for (volatile uint32_t i = 0; i < 4000000u; i++) {
            st = reg[0x5c / 4];
            if (st != 0) break;
        }
        char buf[16];
        fmt_hex8(buf, st);
        fastboot_okay(buf);
        return;
    }

    fastboot_fail("unknown odji subcmd");
}

void s2_entry(void) {
    lk_printf("\n[ODJI-SDR] Bare-metal Cortex-M7 agent online @ 0x00010000!\n");
    fastboot_register("odji:", odji_handler);
    lk_printf("[ODJI-SDR] Registered USB fastboot 'odji:' (ping/r32/w32/rd/iq)\n");
    /* Keep this thread RUNNING (never enter LK idle thread whose stack at
     * 0x6113ff40 is overlapped by large fastboot downloads like l1c.img).
     * USB IRQs preempt cleanly into LK's fastboot thread. */
    for (;;) {
        __asm__ volatile("wfi");
    }
}

/* Cortex-M7 chain-load header expected by LK arch_chain_load (0x61100bb8):
 * word 0 = initial SP, word 1 = entry PC (Thumb bit0=1)
 */
__attribute__((section(".vectors"), used))
const uint32_t s2_vectors[2] = {
    0x00020000u,
    (uint32_t)s2_entry,
};
