/* sv_vplane.h - HYBRID: live analog video on a hardware VIDEO plane (NV12) under dji_glasses's UI plane.
 *
 * DJI display HAL (libduml_hal.so / libduml_fb.so), as the stock live-view sink (libOmxLiveDispSink.so) uses it:
 *   duss_hal_display_aquire_plane(disp, type, &id)   type 1 = the video plane (hw plane 4), 6 = explicit *id
 *   duss_hal_display_plane_blending_set(disp, id, &blend)   video: {en 1, mode 1, alpha 0xff}
 *   fb_mem_alloc_with_info(NULL, w, h, fmt, 0, 0, flags, frame)   fills the duss frame and allocates ION memory
 *     (returns the mapped vaddr); duss_hal_display_push_frame(disp, id, frame); fb_mem_free(&frame.mem) and
 *     release_plane on exit.
 * duss frame (0x1c0 bytes here, the HAL reads up to +0xb4): +0x20 mem handle, +0x28 pixfmt, +0x38 w, +0x3c h,
 * planes from +0x40 (0x1c each: stride, offset, -, height, size), +0xb0 plane count.
 * Pixel format 2 = DUSS_PIXFMT_YUV8_SP420_YUV (NV12). The display handle is dji_glasses's own (display hook). */
#ifndef SV_VPLANE_H
#define SV_VPLANE_H

#include <dlfcn.h>
#include <stdint.h>
#include <string.h>

#define SV_VP_NBUF   4         /* staging writes the next buffer while the last 2 pushed may still be queued / shown */
#define SV_VP_W      1920
#define SV_VP_H      1080
#define SV_VP_NV12   2
#define SV_VP_FRAME  0x1c0
#define SV_VP_ALIGN  256         /* lcdc_check_frameinfo_v2 rejects (silently: push still returns 0) strides not 256-aligned */

typedef struct {
    int (*aquire)(void *, int, uint8_t *);
    int (*release)(void *, int);
    int (*blending)(void *, int, void *);
    int (*push)(void *, int, void *);
    int (*mem_map)(void *, void **);
    int (*mem_unmap)(void *);
    int (*mem_sync)(void *, int);
    int (*fb_init)(void);
    void *(*fb_alloc)(void *, int, int, int, int, int, int, void *);   /* -> mapped vaddr, NULL on failure */
    int (*fb_free)(void **);                     /* fb_mem_free(&frame.mem): unmaps + frees */
} sv_vp_api_t;

typedef struct {
    sv_vp_api_t api;
    int      api_ok;
    void    *disp;
    int      plane;                       /* acquired hw plane id, -1 = none */
    uint8_t  frame[SV_VP_NBUF][SV_VP_FRAME] __attribute__((aligned(16)));
    uint8_t *va[SV_VP_NBUF];
    int      ystride, uvstride, uvoff;
    int      next;                        /* buffer to fill next */
    unsigned long pushes, push_err;
} sv_vplane_t;

static inline void *sv_vp_sym(const char *lib, const char *name)
{
    void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
    if (!h) h = dlopen(lib, RTLD_NOW);
    return h ? dlsym(h, name) : NULL;
}

static inline int sv_vp_resolve(sv_vplane_t *v)
{
    if (v->api_ok) return 1;
    sv_vp_api_t *a = &v->api;
    a->aquire   = (int (*)(void *, int, uint8_t *))sv_vp_sym("libduml_hal.so", "duss_hal_display_aquire_plane");
    a->release  = (int (*)(void *, int))sv_vp_sym("libduml_hal.so", "duss_hal_display_release_plane");
    a->blending = (int (*)(void *, int, void *))sv_vp_sym("libduml_hal.so", "duss_hal_display_plane_blending_set");
    a->push     = (int (*)(void *, int, void *))sv_vp_sym("libduml_hal.so", "duss_hal_display_push_frame");
    a->mem_map  = (int (*)(void *, void **))sv_vp_sym("libduml_hal.so", "duss_hal_mem_map");
    a->mem_unmap = (int (*)(void *))sv_vp_sym("libduml_hal.so", "duss_hal_mem_unmap");
    a->mem_sync = (int (*)(void *, int))sv_vp_sym("libduml_hal.so", "duss_hal_mem_sync");
    a->fb_init  = (int (*)(void))sv_vp_sym("libduml_fb.so", "fb_mem_init");
    a->fb_alloc = (void *(*)(void *, int, int, int, int, int, int, void *))sv_vp_sym("libduml_fb.so", "fb_mem_alloc_with_info");
    a->fb_free  = (int (*)(void **))sv_vp_sym("libduml_fb.so", "fb_mem_free");
    v->api_ok = a->aquire && a->release && a->blending && a->push && a->mem_map && a->fb_init && a->fb_alloc;
    return v->api_ok;
}

static inline void *sv_vp_mem(const sv_vplane_t *v, int k) { return *(void *const *)(v->frame[k] + 0x20); }

/* release the plane and the buffers (safe on a partly opened plane) */
static inline void sv_vp_close(sv_vplane_t *v)
{
    if (v->plane >= 0 && v->disp && v->api.release) v->api.release(v->disp, v->plane);
    v->plane = -1;
    for (int k = 0; k < SV_VP_NBUF; k++) {
        void *m = sv_vp_mem(v, k);
        if (m && v->api.fb_free) v->api.fb_free((void **)(v->frame[k] + 0x20));
        memset(v->frame[k], 0, SV_VP_FRAME);
        v->va[k] = NULL;
    }
    v->disp = NULL;
}

/* acquire the video plane on disp and allocate SV_VP_NBUF black NV12 1920x1080 frames; 0 = ok, else the failed
 * step (*rc_out its return code). On failure the caller logs, then calls sv_vp_close. */
static inline int sv_vp_open(sv_vplane_t *v, void *disp, int *rc_out)
{
    int rc = 0;
    v->plane = -1;
    if (!sv_vp_resolve(v)) return 1;
    v->disp = disp;
    rc = v->api.fb_init();
    if (rc) { *rc_out = rc; return 2; }
    for (int k = 0; k < SV_VP_NBUF; k++) {
        memset(v->frame[k], 0, SV_VP_FRAME);
        void *va = v->api.fb_alloc(NULL, SV_VP_W, SV_VP_H, SV_VP_NV12, SV_VP_ALIGN, 0, 0, v->frame[k]);
        if (!va || !sv_vp_mem(v, k)) { *rc_out = 0; return 3; }
        v->va[k] = (uint8_t *)va;                 /* fb_mem_alloc maps it; fb_mem_free unmaps */
    }
    const uint8_t *f = v->frame[0];
    v->ystride = *(const int *)(f + 0x40);
    v->uvoff = *(const int *)(f + 0x60);
    v->uvstride = *(const int *)(f + 0x5c);
    if (*(const int *)(f + 0x28) != SV_VP_NV12 || *(const int *)(f + 0xb0) != 2 || v->ystride < SV_VP_W ||
        v->uvstride < SV_VP_W || v->uvoff < v->ystride * SV_VP_H || v->ystride % SV_VP_ALIGN || v->uvstride % SV_VP_ALIGN) {
        *rc_out = *(const int *)(f + 0x28);
        return 5;
    }
    for (int k = 0; k < SV_VP_NBUF; k++) {        /* NV12 black */
        memset(v->va[k], 16, (size_t)v->ystride * SV_VP_H);
        memset(v->va[k] + v->uvoff, 128, (size_t)v->uvstride * (SV_VP_H / 2));
    }
    uint8_t id = 0;
    rc = v->api.aquire(disp, 1, &id);             /* type 1: the video plane */
    if (rc) { id = 4; rc = v->api.aquire(disp, 6, &id); }
    if (rc) { *rc_out = rc; return 6; }
    v->plane = id;
    uint8_t blend[0x40];
    memset(blend, 0, sizeof blend);
    blend[0] = 1;                                 /* enable */
    blend[1] = 1;                                 /* video plane mode */
    *(uint32_t *)(blend + 4) = 0xff;              /* global alpha */
    rc = v->api.blending(disp, v->plane, blend);
    if (rc) { *rc_out = rc; return 7; }
    v->next = 0;
    v->pushes = v->push_err = 0;
    *rc_out = 0;
    return 0;
}

/* NV12 planes of buffer k */
static inline uint8_t *sv_vp_y(const sv_vplane_t *v, int k) { return v->va[k]; }
static inline uint8_t *sv_vp_uv(const sv_vplane_t *v, int k) { return v->va[k] + v->uvoff; }

/* show buffer k (filled): cache clean, then queue it on the plane (latched at the next vsync) */
static inline int sv_vp_push(sv_vplane_t *v, int k)
{
    if (v->plane < 0) return -1;
    if (v->api.mem_sync) v->api.mem_sync(sv_vp_mem(v, k), 0x16);   /* CPU wrote -> device reads (as libOmxEagleC2d after memset) */
    int rc = v->api.push(v->disp, v->plane, v->frame[k]);
    if (rc) v->push_err++;
    else v->pushes++;
    return rc;
}

#endif
