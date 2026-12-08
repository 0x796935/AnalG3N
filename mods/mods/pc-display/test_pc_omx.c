/*
 * Host test for pc_omx with a fake OMX core (x86-64, no device).
 *
 * Verifies the documented E420Z sequence without any vendor library:
 * component names, sink URL, port discovery, tunnel (dec 1 -> sink 0),
 * NV12/stride 2048, only decoder-input + sink-sub buffers allocated, the
 * codec-config buffer, AU feeding, and teardown.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ODJI_OMX_TEST 1
#include "pc_omx.h"

typedef struct {
    int kind; /* 0 = decoder, 1 = sink */
    int valid;
    OMX_CALLBACKTYPE cbs;
    OMX_PTR app;
    OMX_PARAM_PORTDEFINITIONTYPE pd[4];
} fake_comp_t;

static struct {
    char dec_name[128];
    char sink_name[128];
    fake_comp_t *dec, *sink;
    int url_calls, url_nsize, url_version;
    char url[256];
    int tunnel_calls;
    OMX_U32 tunnel_dec_out, tunnel_sink_in;
    int dec_alloc[4], sink_alloc[4];
    int empty_cfg, empty_au;
    int free_buffers, free_handles;
    int inits, deinits;
} g;

static void reset_g(void)
{
    memset(&g, 0, sizeof g);
}

static void init_pd(OMX_PARAM_PORTDEFINITIONTYPE *pd, OMX_U32 port,
                    OMX_DIRTYPE dir, int w, int h, OMX_U32 size,
                    OMX_U32 nbuf, OMX_U32 stride, OMX_U32 slice)
{
    memset(pd, 0, sizeof *pd);
    pd->nSize = sizeof *pd;
    pd->nVersion.s.nVersionMajor = 1;
    pd->nPortIndex = port;
    pd->eDir = dir;
    pd->nBufferCountMin = 4;
    pd->nBufferCountActual = nbuf;
    pd->nBufferSize = size;
    pd->format.video.nFrameWidth = (OMX_U32)w;
    pd->format.video.nFrameHeight = (OMX_U32)h;
    pd->format.video.nStride = stride;
    pd->format.video.nSliceHeight = slice;
    pd->format.video.eColorFormat = OMX_COLOR_FormatYUV420SemiPlanar;
    pd->format.video.eCompressionFormat = OMX_VIDEO_CodingUnused;
}

static OMX_ERRORTYPE fake_init(void)
{
    g.inits++;
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_deinit(void)
{
    g.deinits++;
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_get_handle(OMX_HANDLETYPE *h, OMX_STRING name,
                                     OMX_PTR app, OMX_CALLBACKTYPE *cbs)
{
    fake_comp_t *c = calloc(1, sizeof *c);
    assert(c);
    c->app = app;
    c->cbs = *cbs;
    c->valid = 1;
    if (strstr(name, "decoder")) {
        c->kind = 0;
        snprintf(g.dec_name, sizeof g.dec_name, "%s", name);
        init_pd(&c->pd[0], 0, OMX_DirInput, 1920, 1080, 0x600000, 16, 1920,
                1080);
        c->pd[0].format.video.eCompressionFormat = OMX_VIDEO_CodingAVC;
        init_pd(&c->pd[1], 1, OMX_DirOutput, 1920, 1080, 3110400, 7, 1920,
                1080);
        c->pd[2].nPortIndex = 2; /* invalid */
        g.dec = c;
    } else {
        c->kind = 1;
        snprintf(g.sink_name, sizeof g.sink_name, "%s", name);
        init_pd(&c->pd[0], 0, OMX_DirInput, 1920, 1080, 3317760, 7, 2048,
                1080);
        init_pd(&c->pd[1], 1, OMX_DirInput, 640, 360, 345600, 7, 640, 360);
        c->pd[2].nPortIndex = 2;
        c->pd[3].nPortIndex = 3;
        g.sink = c;
    }
    *h = c;
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_free_handle(OMX_HANDLETYPE h)
{
    g.free_handles++;
    free(h);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_setup_tunnel(OMX_HANDLETYPE a, OMX_U32 ap,
                                       OMX_HANDLETYPE b, OMX_U32 bp)
{
    (void)a;
    (void)b;
    g.tunnel_calls++;
    g.tunnel_dec_out = ap;
    g.tunnel_sink_in = bp;
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_get_param(OMX_HANDLETYPE h, OMX_INDEXTYPE idx,
                                    OMX_PTR p)
{
    fake_comp_t *c = h;
    if (idx != OMX_IndexParamPortDefinition) return OMX_ErrorUnsupportedIndex;
    OMX_PARAM_PORTDEFINITIONTYPE *in = p;
    OMX_U32 port = in->nPortIndex;
    if (port > 3 || c->pd[port].nSize == 0) return OMX_ErrorBadParameter;
    memcpy(p, &c->pd[port], sizeof c->pd[port]);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_set_param(OMX_HANDLETYPE h, OMX_INDEXTYPE idx,
                                    OMX_PTR p)
{
    fake_comp_t *c = h;
    if ((OMX_U32)idx == 0x0100000Du) {
        g.url_calls++;
        g.url_nsize = (int)(*(OMX_U32 *)p);
        g.url_version = (int)(*((OMX_U32 *)p + 1));
        snprintf(g.url, sizeof g.url, "%s", (char *)p + 8);
        return OMX_ErrorNone;
    }
    if (idx != OMX_IndexParamPortDefinition) return OMX_ErrorUnsupportedIndex;
    OMX_PARAM_PORTDEFINITIONTYPE *in = p;
    OMX_U32 port = in->nPortIndex;
    if (port > 3) return OMX_ErrorBadParameter;
    memcpy(&c->pd[port], in, sizeof c->pd[port]);
    /* the real sink aligns the main stride to 2048 (align256(1920)) */
    if (c->kind == 1 && port == 0) {
        c->pd[port].format.video.nStride = 2048;
        c->pd[port].nBufferSize = 2048 * 1080 * 3 / 2;
    }
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_send_cmd(OMX_HANDLETYPE h, OMX_COMMANDTYPE cmd,
                                   OMX_U32 param, OMX_PTR data)
{
    fake_comp_t *c = h;
    if (cmd == OMX_CommandStateSet)
        c->cbs.EventHandler(h, c->app, OMX_EventCmdComplete,
                            OMX_CommandStateSet, param, data);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_alloc(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **out,
                                OMX_U32 port, OMX_PTR app, OMX_U32 size)
{
    fake_comp_t *c = h;
    OMX_BUFFERHEADERTYPE *b = calloc(1, sizeof *b);
    assert(b);
    b->pBuffer = malloc(size);
    assert(b->pBuffer);
    memset(b->pBuffer, 0, size);
    b->nAllocLen = size;
    b->pAppPrivate = app;
    *out = b;
    if (c->kind == 0) g.dec_alloc[port]++;
    else g.sink_alloc[port]++;
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_free_buf(OMX_HANDLETYPE h, OMX_U32 port,
                                   OMX_BUFFERHEADERTYPE *b)
{
    (void)h;
    (void)port;
    g.free_buffers++;
    free(b->pBuffer);
    free(b);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_empty(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b)
{
    fake_comp_t *c = h;
    if (c->kind == 0) {
        if (b->nFlags & OMX_BUFFERFLAG_CODECCONFIG) g.empty_cfg++;
        else g.empty_au++;
    }
    c->cbs.EmptyBufferDone(h, c->app, b);
    return OMX_ErrorNone;
}

static OMX_ERRORTYPE fake_fill(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b)
{
    (void)h;
    (void)b;
    return OMX_ErrorNone;
}

static void test_config_extraction(void)
{
    const uint8_t au[] = {
        0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1e,       /* SPS */
        0, 0, 0, 1, 0x68, 0xce, 0x3c, 0x80,       /* PPS */
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x00        /* IDR */
    };
    uint8_t out[64];
    size_t n = pc_omx_config_from_au(au, sizeof au, out, sizeof out);
    assert(n == 16); /* SPS + PPS, no IDR */
    assert(out[4] == 0x67);
    assert(out[12] == 0x68);

    const uint8_t idr[] = {0, 0, 1, 0x65, 0x88};
    assert(pc_omx_config_from_au(idr, sizeof idr, out, sizeof out) == 0);
    printf("  config extraction: OK\n");
}

int main(void)
{
    test_config_extraction();

    reset_g();
    pc_omx_api_t api = {
        .Init = fake_init,
        .Deinit = fake_deinit,
        .GetHandle = fake_get_handle,
        .FreeHandle = fake_free_handle,
        .SetupTunnel = fake_setup_tunnel,
        .SetParameter = fake_set_param,
        .GetParameter = fake_get_param,
        .SendCommand = fake_send_cmd,
        .AllocateBuffer = fake_alloc,
        .FreeBuffer = fake_free_buf,
        .EmptyThisBuffer = fake_empty,
        .FillThisBuffer = fake_fill,
    };

    pc_omx_t *o = pc_omx_open(&api, NULL, NULL);
    assert(o);
    assert(pc_omx_ready(o));

    /* component names */
    assert(strstr(g.dec_name, "OMX.dji.video_decoder.avc.vc8000d"));
    assert(strstr(g.sink_name, "OMX.dji.iv_renderer.yuv.extra_blending"));

    /* sink URL parameter 0x0100000D */
    assert(g.url_calls == 1);
    assert(g.url_nsize == (int)strlen(g.url) + 0xd);
    assert(g.url_version == 1);
    assert(strstr(g.url, "display_frame_rate_map.json"));

    /* tunnel decoder output 1 -> sink main 0 */
    assert(g.tunnel_calls == 1);
    assert(g.tunnel_dec_out == 1);
    assert(g.tunnel_sink_in == 0);

    /* only decoder input + sink sub buffers are allocated */
    assert(g.dec_alloc[0] == 16);
    assert(g.dec_alloc[1] == 0);
    assert(g.sink_alloc[0] == 0);
    assert(g.sink_alloc[1] == 7);

    /* NV12 + the sink's 2048 stride */
    assert(g.dec->pd[0].format.video.eCompressionFormat == OMX_VIDEO_CodingAVC);
    assert(g.dec->pd[1].format.video.eColorFormat ==
           OMX_COLOR_FormatYUV420SemiPlanar);
    assert(g.sink->pd[0].format.video.nStride == 2048);
    assert(g.sink->pd[0].format.video.eColorFormat ==
           OMX_COLOR_FormatYUV420SemiPlanar);

    /* feed: first AU carries SPS/PPS, then three AUs total */
    const uint8_t au1[] = {
        0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1e,
        0, 0, 0, 1, 0x68, 0xce, 0x3c, 0x80,
        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x00
    };
    const uint8_t au2[] = {0, 0, 0, 1, 0x41, 0x9a, 0x00};
    assert(pc_omx_feed(o, au1, sizeof au1) == 0);
    assert(pc_omx_feed(o, au2, sizeof au2) == 0);
    assert(pc_omx_feed(o, au2, sizeof au2) == 0);
    assert(g.empty_cfg == 1);
    assert(g.empty_au == 3);

    pc_omx_close(o);
    assert(g.free_handles == 2);
    assert(g.free_buffers == 16 + 7);
    assert(g.deinits == 1);

    printf("test_pc_omx: OK (names, url, tunnel 1->0, 16 in + 7 sub, NV12/2048, "
           "cfg+3 AUs, teardown)\n");
    return 0;
}
