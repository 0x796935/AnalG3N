/*
 * mod_switch_aircraft — Adds native "Analog FPV" entry into DJI Goggles 3's
 * Stock "Status -> Switch Aircraft" menu (DuStatusMenuUavSwitchMenu).
 *
 * How it works (100% volatile RAM-only, zero /system or /vendor writes):
 *   - Resolves exported Embedded Wizard symbols from already-loaded libew_gls.so:
 *       * __vmt_DuStatusMenuUavSwitchItemMenuDataSource (slot 11 Size, slot 12 At)
 *       * DuStatusMenuUavSwitchDataSource_OnGetToSetUavType (GOT +0x6cc0a38)
 *       * DuStatusMenuUavSwitchDataSource_OnSetToSetUavType (GOT +0x6cc0a40)
 *       * DuStatusMenuUavSwitchDataSource_DismissCurrentMenu
 *   - Runtime-verifies every function pointer before patching anything.
 *   - Appends 1 extra item ("Analog FPV") cloned from a live stock aircraft row
 *     so it renders natively with DJI styling, font, icon, and radio checkmark.
 *   - Clicking "Analog FPV" plays DJI's native confirm sound, dismisses the
 *     Switch Aircraft menu, and sends "set-mode analog" to s2_sdr_daemon (which
 *     displays the volatile setup popup and transitions to live Analog FPV).
 *   - Clicking any stock DJI aircraft while Analog mode is active sends
 *     "set-mode digital" (which displays the revert popup and hardware-resets
 *     Sparrow2 back to stock DJI O4 digital RF).
 *
 * License: GPL-3.0-or-later. Original code for OpenDJI.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#ifdef __linux__
#include <elf.h>
#include <link.h>
#endif

#include "../../api.h"
#include "sa_md5.h"

#define SA_DIR          "/data/local/tmp/odji"
#define SA_CMD_FILE     SA_DIR "/analog.cmd"
#define SA_LOG_FILE     SA_DIR "/switch-aircraft.log"
#define SA_CANVAS_FILE  "/tmp/odji-sdr-canvas.bin"
#define SA_POPUP_FILE   "/tmp/odji-rf-popup.txt"

/* Default Goggles 3 (e3t_zv902, fw 01.00.1400/1600) libew_gls.so offsets.
 * At runtime, sa_worker() dynamically resolves VMT slots, GOT slots (via
 * PT_DYNAMIC DT_ANDROID_RELA APS2 / DT_RELA), and AArch64 struct field offsets
 * so mod_switch_aircraft.so adapts automatically across firmware versions; these
 * verified constants serve as fallbacks only. */
#define SA_VMT_SLOT_SIZE        11
#define SA_VMT_SLOT_AT          12
#define SA_VMT_ELF_VADDR        0x6c94ec0UL
#define SA_GOT_GET_DELTA        (0x6cc0a38UL - SA_VMT_ELF_VADDR) /* +0x2bb78 */
#define SA_GOT_SET_DELTA        (0x6cc0a40UL - SA_VMT_ELF_VADDR) /* +0x2bb80 */

/* Per-firmware libew_gls.so GOT slots, keyed by the live library's MD5 so each
 * goggles model/firmware gets the offsets that match IT — a single hardcoded set
 * points at the wrong GOT on any other build and crashes the UI. These are the
 * safe fallback; sa_worker() still prefers the dynamic ELF resolver below, and
 * verifies all 4 pointers before patching either way. vmt/got are file vaddrs;
 * only (got - vmt) is used (ASLR-invariant), added to the dlsym'd live vmt. */
typedef struct { const char *md5; unsigned long vmt, got_get, got_set; } sa_fw_offsets_t;
static const sa_fw_offsets_t SA_FW_TABLE[] = {
    {"6f9dbbb92ca4dc56c1e877283b8c3190", 0x6c94ec0UL, 0x6cc0a38UL, 0x6cc0a40UL}, /* G3 e3t_zv902 01.00.1600 */
    {"83d4fa08421cf230c44b8a086b39c6da", 0x68f7d20UL, 0x6a20cd0UL, 0x6a20cd8UL}, /* G3 e3t_zv902 10.00.62.24 */
    {"7d3cbbefcdeddc8863127bf3b2bfac67", 0x61f6500UL, 0x6318b08UL, 0x6318b10UL}, /* N3 e3t_zv300 01.00.0900 */
};
static unsigned long g_got_get_delta = SA_GOT_GET_DELTA;
static unsigned long g_got_set_delta = SA_GOT_SET_DELTA;
#define SA_DS_OFF_CUR_IDX       0x230
#define SA_DS_OFF_LUT_COUNT     0x26c
#define SA_DS_OFF_SYNCING       0x271
#define SA_ITEM_SIZE            0x98
#define SA_DT_ANDROID_RELA      0x6000000fUL
#define SA_DT_ANDROID_RELASZ    0x60000010UL
#define SA_R_AARCH64_GLOB_DAT   1025u

static int g_off_cur_idx   = SA_DS_OFF_CUR_IDX;
static int g_off_lut_count = SA_DS_OFF_LUT_COUNT;
static int g_off_syncing   = SA_DS_OFF_SYNCING;
static size_t g_item_size  = SA_ITEM_SIZE;

typedef int   (*sa_size_fn)(void *ds);
typedef void *(*sa_at_fn)(void *ds, int idx);
typedef int   (*sa_get_uav_fn)(void *self);
typedef void  (*sa_set_uav_fn)(void *self, int idx);
typedef void  (*sa_dismiss_fn)(void *self);

static volatile int g_run = 0;
static pthread_t g_thread;

static sa_size_fn      g_orig_size;
static sa_at_fn        g_orig_at;
static sa_get_uav_fn   g_orig_get_uav;
static sa_set_uav_fn   g_orig_set_uav;
static sa_dismiss_fn   g_dismiss;

/* Cloned MxBindableMenuItemData for the "Analog FPV" row */
static uint8_t g_analog_item[256] __attribute__((aligned(8)));

/* Static immutable Embedded Wizard 11.00 XString literals (0x4557 header + UTF-16LE + NUL).
 * Unlike EwNewStringAnsi() (which allocates on EW's GC heap list and gets freed by
 * EwDisposeStrings() even after EwShareString(), crashing VerifyString()->EwPanic() on
 * subsequent Switch Aircraft popup opens!), static literals live outside EW's heap lists
 * (EwCanMarkString()==0), always pass VerifyString() ([-1] == 0x4557), and are 100%
 * immune to EW garbage collection and rapid menu clicking forever! */
static uint16_t g_ew_title_buf[] __attribute__((aligned(4))) = {
    0x4557u, 'A','n','a','l','o','g',' ','F','P','V', 0u
};
static uint16_t g_ew_tag_buf[] __attribute__((aligned(4))) = {
    0x4557u, 'a','n','a','l','o','g','_','f','p','v', 0u
};
static uint64_t g_last_switch_ms = 0u;

static void sa_log(const char *fmt, ...)
{
    FILE *f = fopen(SA_LOG_FILE, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "[switch-aircraft] ");
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    va_end(ap);
    fclose(f);
}

static int sa_is_analog_active(void)
{
    struct stat st;
    return stat(SA_CANVAS_FILE, &st) == 0;
}

static int sa_is_rf_switching(void)
{
    struct stat st;
    return stat(SA_POPUP_FILE, &st) == 0;
}

static uint64_t sa_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void sa_send_cmd(const char *cmd)
{
    FILE *f = fopen(SA_CMD_FILE, "a");
    if (!f) return;
    fprintf(f, "%s\n", cmd);
    fclose(f);
    sa_log("sent cmd: %s", cmd);
}

static int sa_is_ui(void)
{
    char comm[32] = {0};
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) return 0;
    if (!fgets(comm, sizeof comm, f)) comm[0] = 0;
    fclose(f);
    return strstr(comm, "dji_glasses") != NULL;
}

static int sa_patch_ptr(void **slot, void *expected, void *replacement, const char *name)
{
    if (!slot || *slot != expected) {
        sa_log("verify failed for %s: slot=%p got=%p expected=%p",
               name, (void *)slot, slot ? *slot : NULL, expected);
        return 0;
    }
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    uintptr_t page = (uintptr_t)slot & ~((uintptr_t)ps - 1u);
    if (mprotect((void *)page, (size_t)ps, PROT_READ | PROT_WRITE) != 0) {
        sa_log("mprotect RW failed for %s", name);
        return 0;
    }
    *slot = replacement;
    __builtin___clear_cache((char *)slot, (char *)slot + sizeof(void *));
    /* Keep PROT_READ|PROT_WRITE: __vmt lives on a shared writable .data page
     * alongside DuStatusMenugUavSwitchDataSource, so never strip PROT_WRITE! */
    sa_log("patched %s (%p -> %p)", name, expected, replacement);
    return 1;
}

static int sa_find_vmt_slot(void *const *vmt, int min_slot, int max_slot, const void *target)
{
    if (!vmt || !target || min_slot < 0 || max_slot <= min_slot) return -1;
    for (int i = min_slot; i < max_slot; i++) {
        if (vmt[i] == target) return i;
    }
    return -1;
}

static int64_t sa_sleb128(const uint8_t *buf, size_t len, size_t *pos)
{
    uint64_t res = 0;
    unsigned shift = 0;
    while (*pos < len) {
        uint8_t b = buf[(*pos)++];
        if (shift < 64u) res |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7u;
        if ((b & 0x80u) == 0u) {
            if ((b & 0x40u) && shift < 64u) res |= (~0ULL << shift);
            return (int64_t)res;
        }
    }
    return 0;
}

typedef const char *(*sa_sym_name_fn)(uint32_t sym_idx, void *ctx);

/* Decode Android APS2 packed .rela.dyn to locate R_AARCH64_GLOB_DAT GOT offsets
 * for two named symbols (firmware-independent across all libew_gls.so builds). */
static int sa_decode_aps2_got(const uint8_t *buf, size_t len,
                              sa_sym_name_fn sym_name, void *ctx,
                              const char *name_a, uintptr_t *out_a,
                              const char *name_b, uintptr_t *out_b)
{
    if (!buf || len < 6u || buf[0] != 'A' || buf[1] != 'P' || buf[2] != 'S' || buf[3] != '2')
        return 0;
    size_t pos = 4u;
    int64_t total = sa_sleb128(buf, len, &pos);
    int64_t offset = sa_sleb128(buf, len, &pos);
    int64_t addend = 0;
    int64_t done = 0;
    int found = 0;
    if (total <= 0 || total > 10000000LL) return 0;
    while (done < total && pos < len) {
        int64_t g_size = sa_sleb128(buf, len, &pos);
        int64_t g_flags = sa_sleb128(buf, len, &pos);
        if (g_size <= 0 || g_size > total - done) break;
        int64_t g_delta = (g_flags & 2) ? sa_sleb128(buf, len, &pos) : 0;
        int64_t g_info  = (g_flags & 1) ? sa_sleb128(buf, len, &pos) : 0;
        if ((g_flags & 8) && (g_flags & 4)) {
            addend += sa_sleb128(buf, len, &pos);
        } else if (!(g_flags & 8)) {
            addend = 0;
        }
        for (int64_t i = 0; i < g_size && pos <= len; i++) {
            offset += (g_flags & 2) ? g_delta : sa_sleb128(buf, len, &pos);
            uint64_t info = (uint64_t)((g_flags & 1) ? g_info : sa_sleb128(buf, len, &pos));
            if ((g_flags & 8) && !(g_flags & 4)) addend += sa_sleb128(buf, len, &pos);
            uint32_t rtype = (uint32_t)(info & 0xffffffffu);
            uint32_t sidx  = (uint32_t)(info >> 32);
            if (rtype == SA_R_AARCH64_GLOB_DAT && sidx > 0u) {
                const char *nm = sym_name(sidx, ctx);
                if (nm) {
                    if (out_a && name_a && !*out_a && strcmp(nm, name_a) == 0) {
                        *out_a = (uintptr_t)offset;
                        found++;
                    } else if (out_b && name_b && !*out_b && strcmp(nm, name_b) == 0) {
                        *out_b = (uintptr_t)offset;
                        found++;
                    }
                    if ((!out_a || *out_a) && (!out_b || *out_b)) return found;
                }
            }
            done++;
        }
    }
    (void)addend;
    return found;
}

/* Decode AArch64 field offsets from exported EW getter/setter/size prologues + VMT. */
static void sa_decode_field_offsets(const uint32_t *get_fn, const uint32_t *set_fn,
                                    const uint32_t *size_fn, const uint32_t *item_vmt)
{
    if (get_fn) {
        for (int i = 0; i < 4; i++) {
            uint32_t w = get_fn[i];
            if ((w & 0xffc003ffu) == 0xb9400000u) { /* ldr w0, [x0, #imm*4] */
                int imm = (int)(((w >> 10) & 0xfffu) * 4u);
                if (imm >= 0x40 && imm <= 0x800) { g_off_cur_idx = imm; break; }
            }
        }
    }
    if (size_fn) {
        for (int i = 0; i < 12; i++) {
            uint32_t w = size_fn[i];
            if ((w & 0xffc00000u) == 0xb9400000u) { /* ldr wN, [xM, #imm*4] */
                int imm = (int)(((w >> 10) & 0xfffu) * 4u);
                if (imm >= 0x100 && imm <= 0x800) { g_off_lut_count = imm; break; }
            }
        }
    }
    if (set_fn) {
        for (int i = 0; i < 20; i++) {
            uint32_t w = set_fn[i];
            if ((w & 0xffc00000u) == 0x39400000u) { /* ldrb wN, [xM, #imm] */
                int imm = (int)((w >> 10) & 0xfffu);
                if (imm >= 0x100 && imm <= 0x800) { g_off_syncing = imm; break; }
            }
        }
    }
    if (item_vmt && item_vmt[0] == 0x434c4153u /* "CLAS" */) {
        uint32_t sz = item_vmt[8];
        if (sz >= 0x40u && sz <= 0xf8u && (sz & 7u) == 0u) g_item_size = (size_t)sz;
    }
}

#ifdef __linux__
typedef struct {
    const Elf64_Sym *symtab;
    const char *strtab;
    size_t strsz;
} sa_elf_sym_ctx_t;

static const char *sa_elf_sym_name(uint32_t sidx, void *ctx)
{
    const sa_elf_sym_ctx_t *c = (const sa_elf_sym_ctx_t *)ctx;
    if (!c || !c->symtab || !c->strtab) return NULL;
    uint32_t off = c->symtab[sidx].st_name;
    if (c->strsz > 0u && off >= c->strsz) return NULL;
    return c->strtab + off;
}

typedef struct {
    const char *sym_get;
    const char *sym_set;
    void **got_get;
    void **got_set;
} sa_got_search_t;

static int sa_phdr_cb(struct dl_phdr_info *info, size_t sz, void *data)
{
    (void)sz;
    sa_got_search_t *q = (sa_got_search_t *)data;
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libew_gls.so")) return 0;
    const Elf64_Dyn *dyn = NULL;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = (const Elf64_Dyn *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return 0;
    uintptr_t base = (uintptr_t)info->dlpi_addr;
    const Elf64_Sym *symtab = NULL;
    const char *strtab = NULL;
    size_t strsz = 0u;
    const uint8_t *aps2 = NULL;
    size_t aps2_sz = 0u;
    const Elf64_Rela *rela = NULL;
    size_t rela_sz = 0u;

    for (const Elf64_Dyn *d = dyn; d->d_tag != DT_NULL; d++) {
        uintptr_t p = (uintptr_t)d->d_un.d_ptr;
        if (d->d_tag == DT_SYMTAB) symtab = (const Elf64_Sym *)(p < base ? base + p : p);
        else if (d->d_tag == DT_STRTAB) strtab = (const char *)(p < base ? base + p : p);
        else if (d->d_tag == DT_STRSZ) strsz = (size_t)d->d_un.d_val;
        else if ((uintptr_t)d->d_tag == SA_DT_ANDROID_RELA) aps2 = (const uint8_t *)(p < base ? base + p : p);
        else if ((uintptr_t)d->d_tag == SA_DT_ANDROID_RELASZ) aps2_sz = (size_t)d->d_un.d_val;
        else if (d->d_tag == DT_RELA) rela = (const Elf64_Rela *)(p < base ? base + p : p);
        else if (d->d_tag == DT_RELASZ) rela_sz = (size_t)d->d_un.d_val;
    }
    if (!symtab || !strtab) return 0;
    sa_elf_sym_ctx_t sctx = { symtab, strtab, strsz };
    uintptr_t off_get = 0u, off_set = 0u;
    if (aps2 && aps2_sz >= 6u) {
        sa_decode_aps2_got(aps2, aps2_sz, sa_elf_sym_name, &sctx,
                           q->sym_get, &off_get, q->sym_set, &off_set);
    }
    if ((!off_get || !off_set) && rela && rela_sz >= sizeof(Elf64_Rela)) {
        size_t cnt = rela_sz / sizeof(Elf64_Rela);
        for (size_t i = 0u; i < cnt; i++) {
            uint32_t rtype = (uint32_t)(rela[i].r_info & 0xffffffffu);
            uint32_t sidx  = (uint32_t)(rela[i].r_info >> 32);
            if (rtype != SA_R_AARCH64_GLOB_DAT || sidx == 0u) continue;
            const char *nm = sa_elf_sym_name(sidx, &sctx);
            if (!nm) continue;
            if (!off_get && strcmp(nm, q->sym_get) == 0) off_get = (uintptr_t)rela[i].r_offset;
            else if (!off_set && strcmp(nm, q->sym_set) == 0) off_set = (uintptr_t)rela[i].r_offset;
        }
    }
    if (off_get) q->got_get = (void **)(base + off_get);
    if (off_set) q->got_set = (void **)(base + off_set);
    return 1;
}
#endif

/* ---- Hooked Switch Aircraft DataSource methods ------------------------- */

static int hook_uav_size(void *ds)
{
    if (!g_orig_size) return 0;
    int n = g_orig_size(ds);
    return (n > 0) ? (n + 1) : n;
}

static void *hook_uav_at(void *ds, int idx)
{
    if (!g_orig_at || !g_orig_size) return NULL;
    int n = g_orig_size(ds);
    if (idx >= 0 && idx < n) {
        return g_orig_at(ds, idx);
    }
    if (idx == n && n > 0) {
        /* Clone from the last stock aircraft row (typically O4/O3 Air Unit) so
         * Value/Icon/VMT pointers always belong to the current live DataSource. */
        void *tmpl = g_orig_at(ds, n - 1);
        if (!tmpl) tmpl = g_orig_at(ds, 0);
        if (!tmpl) return NULL;

        memcpy(g_analog_item, tmpl, g_item_size);
        uint64_t *fields = (uint64_t *)g_analog_item;

        /* Re-assert 0x4557 shared/const header defensively and point to static UTF-16LE chars */
        g_ew_title_buf[0] = 0x4557u;
        g_ew_tag_buf[0]   = 0x4557u;
        fields[16] = (uint64_t)(uintptr_t)&g_ew_title_buf[1]; /* +0x80 Title */
        fields[17] = (uint64_t)(uintptr_t)&g_ew_tag_buf[1];   /* +0x88 Tag   */
        return g_analog_item;
    }
    return g_orig_at(ds, 0);
}

static int hook_get_uav(void *self)
{
    if (!self || !g_orig_get_uav) return 0;
    int lut_count = *(int *)((char *)self + g_off_lut_count);
    if (lut_count > 0 && sa_is_analog_active()) {
        return lut_count; /* highlight "Analog FPV" radio button when active */
    }
    return g_orig_get_uav(self);
}

static void hook_set_uav(void *self, int idx)
{
    if (!self || !g_orig_set_uav) return;

    int lut_count = *(int *)((char *)self + g_off_lut_count);
    uint8_t syncing = *(uint8_t *)((char *)self + g_off_syncing);
    int cur_digital_idx = *(int *)((char *)self + g_off_cur_idx);

    /* Internal drone-sync callback: never hijack */
    if (syncing) {
        g_orig_set_uav(self, idx);
        return;
    }

    /* User selected our injected "Analog FPV" row in Switch Aircraft */
    if (lut_count > 0 && idx == lut_count) {
        uint64_t now = sa_now_ms();
        sa_log("user selected Analog FPV in Switch Aircraft (idx=%d)", idx);
        if (g_dismiss) g_dismiss(self);
        if (!sa_is_analog_active() && !sa_is_rf_switching() &&
            (now == 0u || now - g_last_switch_ms >= 600u)) {
            g_last_switch_ms = now;
            sa_send_cmd("set-mode analog");
        }
        return;
    }

    /* User selected a stock DJI aircraft while Analog mode is currently active */
    if (idx >= 0 && idx < lut_count && sa_is_analog_active()) {
        uint64_t now = sa_now_ms();
        sa_log("user selected stock aircraft idx=%d while in Analog -> reverting RF", idx);
        if (!sa_is_rf_switching() && (now == 0u || now - g_last_switch_ms >= 600u)) {
            g_last_switch_ms = now;
            sa_send_cmd("set-mode digital");
        }
        if (idx == cur_digital_idx) {
            if (g_dismiss) g_dismiss(self);
            return;
        }
        g_orig_set_uav(self, idx);
        return;
    }

    /* Normal DJI-to-DJI aircraft switch */
    g_orig_set_uav(self, idx);
}

/* Fingerprint the live libew_gls.so and pick its GOT deltas from SA_FW_TABLE.
 * Unknown md5 -> keep the compile-time fallback; the dynamic resolver and the
 * 4-pointer verify in sa_worker still protect against patching the wrong build. */
static void sa_select_fw_offsets(void)
{
    char hex[33];
    if (sa_md5_file("/system/lib64/libew_gls.so", hex) != 0) {
        sa_log("libew_gls.so md5 unavailable; using dynamic resolver + default offsets");
        return;
    }
    for (size_t i = 0; i < sizeof(SA_FW_TABLE) / sizeof(SA_FW_TABLE[0]); i++) {
        if (strcmp(hex, SA_FW_TABLE[i].md5) == 0) {
            g_got_get_delta = SA_FW_TABLE[i].got_get - SA_FW_TABLE[i].vmt;
            g_got_set_delta = SA_FW_TABLE[i].got_set - SA_FW_TABLE[i].vmt;
            sa_log("libew_gls.so md5=%s -> GOT deltas 0x%lx/0x%lx", hex, g_got_get_delta, g_got_set_delta);
            return;
        }
    }
    sa_log("libew_gls.so md5=%s not in table; relying on dynamic resolver", hex);
}

/* ---- Late installer thread (waits until libew_gls.so is dlopen'd) ------ */

static void *sa_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 160 && g_run; i++) {
        void *ew = dlopen("/system/lib64/libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (!ew) ew = dlopen("libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (!ew) {
            usleep(250 * 1000);
            continue;
        }

        void **vmt = (void **)dlsym(ew, "__vmt_DuStatusMenuUavSwitchItemMenuDataSource");
        g_orig_size    = (sa_size_fn)dlsym(ew, "DuStatusMenuUavSwitchItemMenuDataSource_Size");
        g_orig_at      = (sa_at_fn)dlsym(ew, "DuStatusMenuUavSwitchItemMenuDataSource_At");
        g_orig_get_uav = (sa_get_uav_fn)dlsym(ew, "DuStatusMenuUavSwitchDataSource_OnGetToSetUavType");
        g_orig_set_uav = (sa_set_uav_fn)dlsym(ew, "DuStatusMenuUavSwitchDataSource_OnSetToSetUavType");
        g_dismiss      = (sa_dismiss_fn)dlsym(ew, "DuStatusMenuUavSwitchDataSource_DismissCurrentMenu");

        if (!vmt || !g_orig_size || !g_orig_at || !g_orig_get_uav || !g_orig_set_uav) {
            sa_log("missing symbols in libew_gls.so (vmt=%p size=%p at=%p get=%p set=%p)",
                   (void *)vmt, (void *)g_orig_size, (void *)g_orig_at,
                   (void *)g_orig_get_uav, (void *)g_orig_set_uav);
            return NULL;
        }

        /* Pick the GOT offsets that match THIS libew_gls.so (by md5) before use. */
        sa_select_fw_offsets();

        /* Dynamically resolve VMT slots, struct field offsets, and GOT slots from live
         * libew_gls.so ELF metadata so this mod works across regional/future firmwares;
         * verified 01.00.1600 constants serve as safe fallbacks. */
        int slot_size = sa_find_vmt_slot(vmt, 4, 40, (void *)g_orig_size);
        int slot_at   = sa_find_vmt_slot(vmt, 4, 40, (void *)g_orig_at);
        if (slot_size < 0) slot_size = SA_VMT_SLOT_SIZE;
        if (slot_at   < 0) slot_at   = SA_VMT_SLOT_AT;

        const uint32_t *item_vmt = (const uint32_t *)dlsym(ew, "__vmt_MxBindableMenuItemData");
        sa_decode_field_offsets((const uint32_t *)g_orig_get_uav,
                                (const uint32_t *)g_orig_set_uav,
                                (const uint32_t *)g_orig_size,
                                item_vmt);

        uint8_t *vmt_base = (uint8_t *)vmt;
        void **got_get = (void **)(vmt_base + g_got_get_delta);
        void **got_set = (void **)(vmt_base + g_got_set_delta);
#ifdef __linux__
        {
            sa_got_search_t q = {
                "DuStatusMenuUavSwitchDataSource_OnGetToSetUavType",
                "DuStatusMenuUavSwitchDataSource_OnSetToSetUavType",
                NULL, NULL
            };
            dl_iterate_phdr(sa_phdr_cb, &q);
            if (q.got_get) got_get = q.got_get;
            if (q.got_set) got_set = q.got_set;
        }
#endif

        /* Verify ALL 4 slots match exact expected pointers before patching any */
        if (vmt[slot_size] != (void *)g_orig_size ||
            vmt[slot_at]   != (void *)g_orig_at   ||
            *got_get       != (void *)g_orig_get_uav ||
            *got_set       != (void *)g_orig_set_uav) {
            sa_log("pointer mismatch (firmware differs?) — aborting safely without patching");
            sa_log("  vmt[%d]=%p exp=%p | vmt[%d]=%p exp=%p",
                   slot_size, vmt[slot_size], (void *)g_orig_size,
                   slot_at, vmt[slot_at], (void *)g_orig_at);
            sa_log("  got_get=%p(%p) exp=%p | got_set=%p(%p) exp=%p",
                   (void *)got_get, *got_get, (void *)g_orig_get_uav,
                   (void *)got_set, *got_set, (void *)g_orig_set_uav);
            return NULL;
        }

        int ok = 1;
        ok &= sa_patch_ptr(&vmt[slot_size], (void *)g_orig_size, (void *)hook_uav_size, "UavSwitch.Size");
        ok &= sa_patch_ptr(&vmt[slot_at],   (void *)g_orig_at,   (void *)hook_uav_at,   "UavSwitch.At");
        ok &= sa_patch_ptr(got_get, (void *)g_orig_get_uav, (void *)hook_get_uav, "UavSwitch.OnGetToSetUavType");
        ok &= sa_patch_ptr(got_set, (void *)g_orig_set_uav, (void *)hook_set_uav, "UavSwitch.OnSetToSetUavType");
        sa_log("Switch Aircraft 'Analog FPV' hook %s (vmt=%p slots=%d/%d off=0x%x/0x%x/0x%x sz=0x%zx)",
               ok ? "ACTIVE" : "PARTIAL", (void *)vmt, slot_size, slot_at,
               g_off_cur_idx, g_off_lut_count, g_off_syncing, g_item_size);
        return NULL;
    }
    sa_log("timed out waiting for libew_gls.so");
    return NULL;
}

static int sa_init(void)
{
    if (!sa_is_ui()) return 0;
    g_run = 1;
    if (pthread_create(&g_thread, NULL, sa_worker, NULL) != 0) {
        g_run = 0;
        return -1;
    }
    return 0;
}

static void sa_exit(void)
{
    if (g_run) {
        g_run = 0;
        pthread_join(g_thread, NULL);
    }
}

static const odji_mod_t MOD = {
    .name          = "switch-aircraft",
    .version       = "0.2.0",
    .api_version   = ODJI_MOD_API_VERSION,
    .init          = sa_init,
    .exit          = sa_exit,
    .register_menu = NULL,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}
