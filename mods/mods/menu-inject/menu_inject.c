/*
 * mod_menu_inject — native "ODJI" row in the N3 stock left sidebar.
 *
 * Original code (MIT). The N3 slot map and the EW object-vtable GOT offsets
 * are documented facts from the E420Z N3 app's UI-SDK/UI-INTERNALS docs
 * (MIT project; natartos-derived parts are AGPL — no code is copied here):
 *
 *   MxBindableAbstractMenu slots: 55 Reload, 57 Dismiss, 60 Postreload
 *   data source (menu object + 73*8): 11 Size, 12 At
 *   object vtables: libew_gls.so base + 0x6316bf0 (main), +0x6319460 (more)
 *
 * The mod is opt-in: create /data/local/tmp/odji/menu-inject-on and restart
 * the UI. It patches only the *object* vtable and gives the data source its
 * own vtable copy; the shared class descriptors are never touched.
 *
 * Safety: build-gated to fw 0900 (incremental 29024), no /system writes, no
 * frame suppression, no input hooks. The action only writes a small command
 * file under /data/local/tmp/odji/.
 *
 * Entry points:
 *   odji_mod_entry()                 — odji-mods loader (bionic)
 *   natartos_mod_init(loader_dlsym)  — E420Z/n3mods.so loader (freestanding)
 *
 * Build with -DODJI_LOADER for the odji entry (imports dlsym); without it the
 * mod has no direct libc imports and uses the passed resolver.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>

#ifdef ODJI_LOADER
#include <dlfcn.h>
#endif

#include "../../api.h"

/* ---- raw syscalls (works under both loaders) --------------------------- */

#define __NR_openat     56
#define __NR_read       63
#define __NR_write      64
#define __NR_close      57
#define __NR_mprotect   226
#define __NR_nanosleep  101
#define __NR_mkdirat    34

#define AT_FDCWD        (-100)
#define O_RDONLY        0
#define O_WRONLY        1
#define O_CREAT         0100
#define O_APPEND        02000
#define O_TRUNC         01000
#define PROT_READ       1
#define PROT_WRITE      2

#if defined(__aarch64__)
static long sys_openat(int dirfd, const char *path, int flags, int mode)
{
    register long x0 __asm__("x0") = dirfd;
    register long x1 __asm__("x1") = (long)path;
    register long x2 __asm__("x2") = flags;
    register long x3 __asm__("x3") = mode;
    register long x8 __asm__("x8") = __NR_openat;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return x0;
}

static long sys_read(int fd, void *buf, long n)
{
    register long x0 __asm__("x0") = fd;
    register long x1 __asm__("x1") = (long)buf;
    register long x2 __asm__("x2") = n;
    register long x8 __asm__("x8") = __NR_read;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

static long sys_write(int fd, const void *buf, long n)
{
    register long x0 __asm__("x0") = fd;
    register long x1 __asm__("x1") = (long)buf;
    register long x2 __asm__("x2") = n;
    register long x8 __asm__("x8") = __NR_write;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

static long sys_close(int fd)
{
    register long x0 __asm__("x0") = fd;
    register long x8 __asm__("x8") = __NR_close;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}

static long sys_mprotect(void *addr, long len, int prot)
{
    register long x0 __asm__("x0") = (long)addr;
    register long x1 __asm__("x1") = len;
    register long x2 __asm__("x2") = prot;
    register long x8 __asm__("x8") = __NR_mprotect;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

static void sys_sleep_ms(int ms)
{
    long ts[2] = { ms / 1000, (ms % 1000) * 1000000L };
    register long x0 __asm__("x0") = (long)ts;
    register long x1 __asm__("x1") = 0;
    register long x8 __asm__("x8") = __NR_nanosleep;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
}

static void sys_mkdir(const char *path)
{
    register long x0 __asm__("x0") = AT_FDCWD;
    register long x1 __asm__("x1") = (long)path;
    register long x2 __asm__("x2") = 0755;
    register long x8 __asm__("x8") = __NR_mkdirat;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
}

#else
static long sys_openat(int d,const char *p,int f,int m){(void)d;(void)p;(void)f;(void)m;return -1;}
static long sys_read(int f,void *b,long n){(void)f;(void)b;(void)n;return -1;}
static long sys_write(int f,const void *b,long n){(void)f;(void)b;(void)n;return -1;}
static long sys_close(int f){(void)f;return -1;}
static long sys_mprotect(void *a,long l,int p){(void)a;(void)l;(void)p;return -1;}
static void sys_sleep_ms(int ms){(void)ms;}
static void sys_mkdir(const char *p){(void)p;}
#endif

/* ---- tiny string/memory helpers (no libc) ------------------------------ */

static int s_len(const char *s) { int n = 0; while (s && s[n]) n++; return n; }

static int s_contains(const char *hay, const char *needle)
{
    for (int i = 0; hay[i]; i++) {
        int j = 0;
        while (needle[j] && hay[i + j] == needle[j]) j++;
        if (!needle[j]) return 1;
    }
    return 0;
}

static void m_copy(void *dst, const void *src, long n)
{
    char *d = (char *)dst;
    const char *s = (const char *)src;
    while (n-- > 0) *d++ = *s++;
}

static void m_zero(void *dst, long n)
{
    char *d = (char *)dst;
    while (n-- > 0) *d++ = 0;
}

/* ---- logging / command files ------------------------------------------ */

#define STATE_DIR  "/data/local/tmp/odji"
#define LOG_PATH   STATE_DIR "/menu-inject.log"
#define FLAG_PATH  STATE_DIR "/menu-inject-on"
#define CMD_PATH   STATE_DIR "/menu.cmd"

static void log_line(const char *msg)
{
    int fd = (int)sys_openat(AT_FDCWD, LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    sys_write(fd, "[menu-inject] ", 14);
    sys_write(fd, msg, s_len(msg));
    sys_write(fd, "\n", 1);
    sys_close(fd);
}

static void log_kv(const char *k, unsigned long v)
{
    char buf[96];
    int i = 0;
    while (*k && i < 40) buf[i++] = *k++;
    buf[i++] = '0'; buf[i++] = 'x';
    int started = 0;
    for (int j = 60; j >= 0; j -= 4) {
        int n = (int)((v >> j) & 0xf);
        if (!started && n == 0 && j > 0) continue;
        started = 1;
        buf[i++] = (char)(n < 10 ? '0' + n : 'a' + n - 10);
    }
    if (!started) buf[i++] = '0';
    buf[i] = 0;
    log_line(buf);
}

static int file_exists(const char *path)
{
    int fd = (int)sys_openat(AT_FDCWD, path, O_RDONLY, 0);
    if (fd < 0) return 0;
    sys_close(fd);
    return 1;
}

static void write_cmd(const char *line)
{
    int fd = (int)sys_openat(AT_FDCWD, CMD_PATH,
                             O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    sys_write(fd, line, s_len(line));
    sys_write(fd, "\n", 1);
    sys_close(fd);
    log_line("action -> menu.cmd");
}

/* ---- build gate -------------------------------------------------------- */

static int supported_build(void)
{
    char buf[8192];
    int fd = (int)sys_openat(AT_FDCWD, "/system/build.prop", O_RDONLY, 0);
    if (fd < 0) return 0;
    long n = sys_read(fd, buf, sizeof buf - 1);
    sys_close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return s_contains(buf, "ro.build.version.incremental=29024");
}

/* ---- resolver / EW symbols -------------------------------------------- */

typedef void  (*fn_voidp)(void *);
typedef void *(*fn_newstr)(const char *);
typedef int   (*fn_size)(void *);
typedef void *(*fn_at)(void *, int);
typedef int   (*fn_setnoi)(void *, int);
typedef int   (*fn_pcreate)(unsigned long *, const void *, void *(*)(void *), void *);
typedef int   (*fn_dladdr)(const void *, void *);

static void *(*g_resolve)(void *handle, const char *name);
static fn_voidp g_orig_reload;
static fn_voidp g_orig_dismiss;
static fn_newstr g_new_str;
static fn_setnoi g_set_noi;
static fn_pcreate g_pthread_create;
static fn_dladdr g_dladdr;

static void *g_ew_base;
static void *g_main_vmt;
static void *g_more_vmt;
static int g_patched_main;
static int g_patched_more;

static void *g_ds;
static void *g_ds_vmt[32];
static fn_size g_orig_size;
static fn_at g_orig_at;
static int g_wrapped;

static unsigned char g_item[256] __attribute__((aligned(8)));
static unsigned char g_act[64] __attribute__((aligned(8)));
static int g_item_ready;
static int g_action_id;

#define SLOT_RELOAD    55
#define SLOT_DISMISS   57
#define SLOT_POST      60
#define DS_SIZE        11
#define DS_AT          12
#define DS_OFFSET      (73 * 8)
#define GOT_MAIN       0x6316bf0UL
#define GOT_MORE       0x6319460UL

/* ---- vtable helpers ---------------------------------------------------- */

static int patch_slot(void **v, int slot, void *new_fn, void **out_orig)
{
    void *cur = v[slot];
    if (!cur || cur == new_fn) return cur == new_fn;
    *out_orig = cur;
    unsigned long page = (unsigned long)&v[slot] & ~4095UL;
    if (sys_mprotect((void *)page, 8192, PROT_READ | PROT_WRITE) < 0)
        return 0;
    v[slot] = new_fn;
    sys_mprotect((void *)page, 8192, PROT_READ);
    return 1;
}

static int patch_ds(void *ds)
{
    if (!ds) return 0;
    void **v = *(void ***)ds;
    if (!v) return 0;
    if (v[DS_SIZE] == (void *)0) return 0;

    g_orig_size = (fn_size)v[DS_SIZE];
    g_orig_at = (fn_at)v[DS_AT];
    if (!g_orig_size || !g_orig_at) return 0;

    for (int i = 0; i < 32; i++) g_ds_vmt[i] = v[i];
    g_ds_vmt[DS_SIZE] = (void *)0; /* set below after wrap functions exist */
    g_ds_vmt[DS_AT] = (void *)0;
    g_ds = ds;
    return 1;
}

/* ---- data-source wrapper ---------------------------------------------- */

static int wrap_size(void *ds)
{
    if (!g_orig_size) return 0;
    if (ds == g_ds) return g_orig_size(ds) + 1;
    return g_orig_size(ds);
}

static void *wrap_at(void *ds, int index)
{
    if (!g_orig_at) return 0;
    if (ds == g_ds) {
        if (index == 0) return g_item_ready ? g_item : g_orig_at(ds, 0);
        return g_orig_at(ds, index - 1);
    }
    return g_orig_at(ds, index);
}

static void install_wrap(void *ds)
{
    g_ds_vmt[DS_SIZE] = (void *)wrap_size;
    g_ds_vmt[DS_AT] = (void *)wrap_at;
    *(void ***)ds = g_ds_vmt;   /* the data-source object itself is writable */
    g_wrapped = 1;
    log_line("data source wrapped");
}

/* ---- item construction ------------------------------------------------- */

/* The single ODJI row cycles through the host action hub commands. The host
 * daemon (mods/host/menu_actions.py) executes each and consumes the file. */
static const char *const MENU_CYCLE[] = {"analog", "open", "capture", "status", "close"};
static int g_cycle;

static const char *menu_next_cmd(int *idx)
{
    int n = (int)(sizeof MENU_CYCLE / sizeof MENU_CYCLE[0]);
    if (*idx < 0) *idx = 0;
    const char *c = MENU_CYCLE[*idx % n];
    *idx = (*idx + 1) % n;
    return c;
}

static void menu_action(void *obj)
{
    (void)obj;
    write_cmd(menu_next_cmd(&g_cycle));
}

static int prepare_item(void *ds)
{
    if (!g_new_str || !g_orig_size || !g_orig_at) return 0;
    int n = g_orig_size(ds);
    if (n < 1) return 0;
    /* Use the first (always-enabled) stock row as the item template, as the
     * E420Z menuinject does; the Settings row is only an icon source. */
    int ti = 0;
    void *tmpl = g_orig_at(ds, ti);
    if (!tmpl) return 0;

    unsigned long *tp = (unsigned long *)tmpl;

    /* 64-byte action clone; [4]=object, [5]=method. */
    if (tp[4]) m_copy(g_act, (void *)tp[4], sizeof g_act);
    else m_zero(g_act, sizeof g_act);
    ((unsigned long *)g_act)[4] = (unsigned long)&g_action_id;
    ((unsigned long *)g_act)[5] = (unsigned long)menu_action;

    /* 256-byte item clone; [4]=action, [5]=icon, [16]=title, [17]=subtitle. */
    m_copy(g_item, tmpl, sizeof g_item);
    unsigned long *d = (unsigned long *)g_item;
    d[4] = (unsigned long)g_act;
    if (tp[5]) d[5] = tp[5];
    void *title = g_new_str("ODJI");
    void *sub = g_new_str("Mods");
    if (!title) return 0;
    d[16] = (unsigned long)title;
    d[17] = sub ? (unsigned long)sub : 0;
    g_item_ready = 1;
    log_line("item ready");
    return 1;
}

/* ---- Reload / Dismiss hooks ------------------------------------------- */

static void hook_reload(void *self)
{
    void *ds = *(void **)((char *)self + DS_OFFSET);
    if (ds) {
        if (!g_wrapped || ds != g_ds) {
            if (patch_ds(ds)) install_wrap(ds);
        }
        if (g_wrapped && ds == g_ds) prepare_item(ds);
    }

    if (g_orig_reload) g_orig_reload(self);

    if (ds && g_wrapped) {
        if (g_set_noi) g_set_noi(self, 0);
        void **v = *(void ***)self;
        if (v && v[SLOT_POST])
            ((fn_voidp)v[SLOT_POST])(self);
    }
}

static void hook_dismiss(void *self)
{
    if (g_orig_dismiss) g_orig_dismiss(self);
}

static int patch_menu(void *vmt, const char *name, int *patched)
{
    if (!vmt || *patched) return 0;
    void **v = (void **)vmt;
    log_kv(name, (unsigned long)vmt);
    int r = patch_slot(v, SLOT_RELOAD, (void *)hook_reload, (void **)&g_orig_reload);
    int d = patch_slot(v, SLOT_DISMISS, (void *)hook_dismiss, (void **)&g_orig_dismiss);
    log_kv("reload=", (unsigned long)r);
    log_kv("dismiss=", (unsigned long)d);
    if (r && d) { *patched = 1; return 1; }
    return 0;
}

/* ---- late init thread -------------------------------------------------- */

static void refresh_vmts(void)
{
    if (!g_ew_base) return;
    void *m = *(void **)((char *)g_ew_base + GOT_MAIN);
    void *o = *(void **)((char *)g_ew_base + GOT_MORE);
    if (m) g_main_vmt = m;
    if (o) g_more_vmt = o;
}

static int resolve_ew(void);

static void *late_thread(void *arg)
{
    (void)arg;
    for (int i = 0; i < 160; i++) {
        sys_sleep_ms(250);
        if (!g_new_str || !g_set_noi || !g_ew_base) {
            if (!resolve_ew()) continue;
        }
        refresh_vmts();
        if (g_main_vmt && ((void **)g_main_vmt)[SLOT_RELOAD]) {
            if (patch_menu(g_main_vmt, "main", &g_patched_main) &&
                (!g_more_vmt || patch_menu(g_more_vmt, "more", &g_patched_more))) {
                log_line("late vtable patch done");
                return 0;
            }
        }
    }
    log_line("late vtable patch timeout");
    return 0;
}

/* ---- common init ------------------------------------------------------- */

/* Resolve the EW symbols and the object-vtable base. This MUST run late:
 * the n3mods loader preloads mods before dji_glasses has dlopen()ed
 * libew_gls.so, so the symbols are not visible at natartos_mod_init time. */
static int resolve_ew(void)
{
    if (!g_resolve) return 0;
    g_new_str = (fn_newstr)g_resolve((void *)0, "EwNewStringAnsi");
    g_set_noi = (fn_setnoi)g_resolve((void *)0, "CoreVerticalList_OnSetNoOfItems");
    void *reload = g_resolve((void *)0, "MxBindableAbstractMenu_Reload");
    if (!g_new_str || !g_set_noi || !reload) return 0;

    /* Dl_info: { const char *fname; void *fbase; const char *sname; void *saddr; } */
    void *info[4] = {0, 0, 0, 0};
    if (!g_dladdr || g_dladdr(reload, info) == 0 || !info[1]) return 0;
    g_ew_base = info[1];
    log_kv("new_str=", (unsigned long)g_new_str);
    log_kv("set_noi=", (unsigned long)g_set_noi);
    log_kv("reload_sym=", (unsigned long)reload);
    log_kv("ew_base=", (unsigned long)g_ew_base);
    return 1;
}

static void common_init(void)
{
    sys_mkdir(STATE_DIR);
    if (!file_exists(FLAG_PATH)) {
        log_line("disabled (no menu-inject-on flag)");
        return;
    }
    if (!supported_build()) {
        log_line("unsupported build (need 0900/29024)");
        return;
    }
    if (!g_resolve) {
        log_line("no resolver");
        return;
    }

    g_pthread_create = (fn_pcreate)g_resolve((void *)0, "pthread_create");
    g_dladdr = (fn_dladdr)g_resolve((void *)0, "dladdr");
    log_kv("pthread=", (unsigned long)g_pthread_create);
    log_kv("dladdr=", (unsigned long)g_dladdr);
    if (!g_pthread_create || !g_dladdr) {
        log_line("missing libc symbols");
        return;
    }

    unsigned long tid = 0;
    if (g_pthread_create(&tid, 0, late_thread, 0) != 0) {
        log_line("pthread_create failed");
        return;
    }
    log_line("late thread started");
}

/* ---- entry points ------------------------------------------------------ */

#ifdef ODJI_LOADER
#ifndef RTLD_NOW
#define RTLD_NOW 2
#endif
#ifndef RTLD_NOLOAD
#define RTLD_NOLOAD 4
#endif
static void *g_ew_handle;
static void *odji_resolve(void *handle, const char *name)
{
    (void)handle;
    void *p = dlsym(RTLD_DEFAULT, name);
    if (p) return p;
    /* libew_gls.so is loaded RTLD_LOCAL by dji_glasses; resolve from its
     * handle explicitly (the E420Z loader does the same). */
    if (!g_ew_handle) {
        g_ew_handle = dlopen("libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (!g_ew_handle)
            g_ew_handle = dlopen("/system/lib64/libew_gls.so",
                                 RTLD_NOW | RTLD_NOLOAD);
    }
    if (g_ew_handle) p = dlsym(g_ew_handle, name);
    return p;
}

static int odji_init(void)
{
    g_resolve = odji_resolve;
    common_init();
    return 0;
}

static void odji_exit(void) { }

static const odji_mod_t MOD = {
    .name = "menu-inject",
    .version = "0.1.0",
    .api_version = ODJI_MOD_API_VERSION,
    .init = odji_init,
    .exit = odji_exit,
    .register_menu = 0,
};

ODJI_MOD_API_EXPORT const odji_mod_t *odji_mod_entry(void)
{
    return &MOD;
}
#endif

__attribute__((visibility("default")))
int natartos_mod_init(void *(*loader_dlsym)(void *, const char *))
{
    g_resolve = loader_dlsym;
    common_init();
    return 1;
}

__attribute__((visibility("default")))
int natartos_mod_register(void *(*loader_dlsym)(void *, const char *))
{
    (void)loader_dlsym;
    return 1;
}

/* ---- host-test hooks --------------------------------------------------- */
#ifdef ODJI_MENU_TEST
void odji_menu_test_reset(void)
{
    g_ds = 0; g_wrapped = 0; g_item_ready = 0;
    g_orig_size = 0; g_orig_at = 0;
}
void odji_menu_test_set_ds(void *ds) { g_ds = ds; g_wrapped = 0; }
int  odji_menu_test_prepare(void *ds) { return prepare_item(ds); }
int  odji_menu_test_wrap_size(void *ds) { return wrap_size(ds); }
void *odji_menu_test_wrap_at(void *ds, int i) { return wrap_at(ds, i); }
void *odji_menu_test_item(void) { return g_item; }
void odji_menu_test_set_fns(fn_size s, fn_at a) { g_orig_size = s; g_orig_at = a; }
void odji_menu_test_set_newstr(fn_newstr f) { g_new_str = f; }
void odji_menu_test_install_wrap(void *ds) { install_wrap(ds); }
const char *odji_menu_test_next_cmd(int *idx) { return menu_next_cmd(idx); }
#endif
