/*
 * analog_routes.c — freestanding antenna/route helpers (no libc).
 */
#include "analog_routes.h"

static char ar_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int ar_ieq(const char *a, const char *b)
{
    while (*a && ar_lower(*a) == ar_lower(*b)) { a++; b++; }
    return *a == 0 && *b == 0;
}

static int ar_atoi(const char *s)
{
    int v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

static const odji_ant_desc_t ANT_DESC[ODJI_ANT_COUNT] = {
    { 0x0cu, 0u, 0x0cu, "auto", "AUTO" },
    { 0x04u, 0u, 0u,    "ant2", "ANT2" },
    { 0x08u, 0u, 0u,    "ant3", "ANT3" },
    { 0x01u, 0u, 0u,    "rx0",  "RX0"  },
    { 0x02u, 0u, 0u,    "rx1",  "RX1"  },
    { 0x0cu, 0u, 0x0cu, "mimo", "MIMO" },
    { 0x0cu, 0u, 0x0cu, "div",  "DIV"  },
    { 0x03u, 0u, 0x03u, "mimo01", "MIMO01" },
    { 0x0cu, 0u, 0x0cu, "combine", "COMBINE" },
};

odji_ant_mode_t odji_ant_parse(const char *s)
{
    if (!s) return ODJI_ANT_COUNT;
    while (*s == ' ' || *s == '\t') s++;
    if (*s >= '0' && *s <= '9') {
        int v = ar_atoi(s);
        return (v >= 0 && v < (int)ODJI_ANT_COUNT) ? (odji_ant_mode_t)v : ODJI_ANT_COUNT;
    }
    for (int i = 0; i < (int)ODJI_ANT_COUNT; i++) {
        if (ar_ieq(s, ANT_DESC[i].name)) return (odji_ant_mode_t)i;
    }
    /* Common aliases. */
    if (ar_ieq(s, "a") || ar_ieq(s, "chain0")) return ODJI_ANT_ANT2;
    if (ar_ieq(s, "b") || ar_ieq(s, "chain1")) return ODJI_ANT_ANT3;
    if (ar_ieq(s, "diversity") || ar_ieq(s, "sel")) return ODJI_ANT_DIV;
    if (ar_ieq(s, "both") || ar_ieq(s, "2x2")) return ODJI_ANT_MIMO;
    return ODJI_ANT_COUNT;
}

const char *odji_ant_name(odji_ant_mode_t mode)
{
    return (mode < ODJI_ANT_COUNT) ? ANT_DESC[mode].name : "?";
}

const char *odji_ant_label(odji_ant_mode_t mode)
{
    return (mode < ODJI_ANT_COUNT) ? ANT_DESC[mode].label : "?";
}

odji_route_t odji_route_parse(const char *s)
{
    if (!s) return ODJI_ROUTE_COUNT;
    while (*s == ' ' || *s == '\t') s++;
    if (*s >= '0' && *s <= '9') {
        int v = ar_atoi(s);
        return (v >= 0 && v < (int)ODJI_ROUTE_COUNT) ? (odji_route_t)v : ODJI_ROUTE_COUNT;
    }
    if (ar_ieq(s, "host16") || ar_ieq(s, "i16") || ar_ieq(s, "host")) return ODJI_ROUTE_HOST_I16;
    if (ar_ieq(s, "host16raw") || ar_ieq(s, "i16raw") || ar_ieq(s, "raw16")) return ODJI_ROUTE_HOST_I16_RAW;
    if (ar_ieq(s, "host8")  || ar_ieq(s, "i8"))  return ODJI_ROUTE_HOST_I8;
    if (ar_ieq(s, "ap8")    || ar_ieq(s, "fm8") || ar_ieq(s, "s8")) return ODJI_ROUTE_AP_S8;
    if (ar_ieq(s, "raw")    || ar_ieq(s, "file")) return ODJI_ROUTE_RAW;
    return ODJI_ROUTE_COUNT;
}

const char *odji_route_name(odji_route_t route)
{
    switch (route) {
    case ODJI_ROUTE_HOST_I16: return "host16";
    case ODJI_ROUTE_HOST_I8:  return "host8";
    case ODJI_ROUTE_AP_S8:    return "ap8";
    case ODJI_ROUTE_RAW:      return "raw";
    case ODJI_ROUTE_HOST_I16_RAW: return "host16raw";
    default:                  return "?";
    }
}

const char *odji_route_label(odji_route_t route)
{
    switch (route) {
    case ODJI_ROUTE_HOST_I16: return "HOST16";
    case ODJI_ROUTE_HOST_I8:  return "HOST8";
    case ODJI_ROUTE_AP_S8:    return "AP8";
    case ODJI_ROUTE_RAW:      return "RAW";
    case ODJI_ROUTE_HOST_I16_RAW: return "HOST16R";
    default:                  return "?";
    }
}

const odji_ant_desc_t *odji_ant_desc(odji_ant_mode_t mode, int g3)
{
    if (mode >= ODJI_ANT_COUNT) mode = ODJI_ANT_AUTO;
    if (!g3 && (mode == ODJI_ANT_RX0 || mode == ODJI_ANT_RX1 || mode == ODJI_ANT_MIMO01)) {
        return &ANT_DESC[ODJI_ANT_AUTO];
    }
    return &ANT_DESC[mode];
}

uint32_t odji_ant_mask_for(odji_ant_mode_t mode, int g3)
{
    return odji_ant_desc(mode, g3)->mask;
}

uint32_t odji_ant_word_for(odji_ant_mode_t mode)
{
    return (mode < ODJI_ANT_COUNT) ? ANT_DESC[mode].word : 0u;
}

int odji_ant_scan_masks(int g3, uint32_t *masks, int max_masks)
{
    static const uint32_t n3_masks[] = { 0x04u, 0x08u };
    static const uint32_t g3_masks[] = { 0x01u, 0x02u, 0x04u, 0x08u };
    const uint32_t *src = g3 ? g3_masks : n3_masks;
    int n = g3 ? 4 : 2;
    if (n > max_masks) n = max_masks;
    for (int i = 0; i < n; i++) masks[i] = src[i];
    return n;
}

int odji_ant_is_pair(odji_ant_mode_t mode)
{
    return mode == ODJI_ANT_MIMO || mode == ODJI_ANT_DIV ||
           mode == ODJI_ANT_MIMO01 || mode == ODJI_ANT_COMBINE;
}

int odji_combine_sign(const int16_t *iq, uint32_t npairs, int32_t *out_dot)
{
    if (out_dot) *out_dot = 0;
    if (!iq || npairs == 0u) return 1;

    uint32_t n = npairs > 8192u ? 8192u : npairs;
    int64_t s0i = 0, s0q = 0, s1i = 0, s1q = 0;
    for (uint32_t k = 0; k < n; k++) {
        s0i += iq[4u * k + 0u]; s0q += iq[4u * k + 1u];
        s1i += iq[4u * k + 2u]; s1q += iq[4u * k + 3u];
    }
    int32_t m0i = (int32_t)(s0i / (int64_t)n), m0q = (int32_t)(s0q / (int64_t)n);
    int32_t m1i = (int32_t)(s1i / (int64_t)n), m1q = (int32_t)(s1q / (int64_t)n);

    int64_t dot = 0;
    for (uint32_t k = 0; k < n; k++) {
        int32_t di0 = (int32_t)iq[4u * k + 0u] - m0i;
        int32_t dq0 = (int32_t)iq[4u * k + 1u] - m0q;
        int32_t di1 = (int32_t)iq[4u * k + 2u] - m1i;
        int32_t dq1 = (int32_t)iq[4u * k + 3u] - m1q;
        dot += (int64_t)di0 * di1 + (int64_t)dq0 * dq1;
    }
    if (out_dot) {
        if (dot > 0x7fffffffLL) *out_dot = 0x7fffffff;
        else if (dot < -0x80000000LL) *out_dot = -0x80000000;
        else *out_dot = (int32_t)dot;
    }
    return dot < 0 ? -1 : 1;
}

void odji_combine_i16(const int16_t *iq, uint32_t npairs, int sign, int16_t *out_iq)
{
    if (!iq || !out_iq) return;
    for (uint32_t k = 0; k < npairs; k++) {
        int32_t i = ((int32_t)iq[4u * k + 0u] + (int32_t)sign * (int32_t)iq[4u * k + 2u]) / 2;
        int32_t q = ((int32_t)iq[4u * k + 1u] + (int32_t)sign * (int32_t)iq[4u * k + 3u]) / 2;
        if (i >  32767) i =  32767; else if (i < -32768) i = -32768;
        if (q >  32767) q =  32767; else if (q < -32768) q = -32768;
        out_iq[2u * k + 0u] = (int16_t)i;
        out_iq[2u * k + 1u] = (int16_t)q;
    }
}

int odji_div_choose(const int16_t *iq, uint32_t npairs,
                    uint64_t *out_pow0, uint64_t *out_pow1)
{
    if (out_pow0) *out_pow0 = 0u;
    if (out_pow1) *out_pow1 = 0u;
    if (!iq || npairs == 0u) return 0;

    int64_t s0i = 0, s0q = 0, s1i = 0, s1q = 0;
    for (uint32_t k = 0; k < npairs; k++) {
        s0i += iq[4u * k + 0u];
        s0q += iq[4u * k + 1u];
        s1i += iq[4u * k + 2u];
        s1q += iq[4u * k + 3u];
    }
    int32_t m0i = (int32_t)(s0i / (int64_t)npairs);
    int32_t m0q = (int32_t)(s0q / (int64_t)npairs);
    int32_t m1i = (int32_t)(s1i / (int64_t)npairs);
    int32_t m1q = (int32_t)(s1q / (int64_t)npairs);

    uint64_t e0 = 0, e1 = 0;
    for (uint32_t k = 0; k < npairs; k++) {
        int32_t di0 = (int32_t)iq[4u * k + 0u] - m0i;
        int32_t dq0 = (int32_t)iq[4u * k + 1u] - m0q;
        int32_t di1 = (int32_t)iq[4u * k + 2u] - m1i;
        int32_t dq1 = (int32_t)iq[4u * k + 3u] - m1q;
        e0 += (uint64_t)(di0 * di0 + dq0 * dq0);
        e1 += (uint64_t)(di1 * di1 + dq1 * dq1);
    }
    if (out_pow0) *out_pow0 = e0;
    if (out_pow1) *out_pow1 = e1;
    return (e1 > e0) ? 1 : 0;
}
