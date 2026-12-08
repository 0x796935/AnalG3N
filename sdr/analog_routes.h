/*
 * analog_routes.h — antenna modes and demod routes for the ODJI analog stack.
 *
 * This is the single place that maps user-facing choices (AUTO / ANT2 / ANT3 /
 * RX0 / RX1 / MIMO / DIV and HOST16 / HOST8 / AP8 / RAW) onto the Sparrow2
 * dump-engine antenna mask, the 64-bit word lane, and the capture/stream
 * command.  The daemon, CLI and analog-menu all use these helpers so the
 * choices stay consistent.
 */
#ifndef ODJI_ANALOG_ROUTES_H
#define ODJI_ANALOG_ROUTES_H

#include <stdint.h>

/* Antenna choices.  RX0/RX1 are G3-only (RXDFE0/RXDFE1). */
typedef enum {
    ODJI_ANT_AUTO = 0,
    ODJI_ANT_ANT2 = 1,
    ODJI_ANT_ANT3 = 2,
    ODJI_ANT_RX0  = 3,
    ODJI_ANT_RX1  = 4,
    ODJI_ANT_MIMO = 5,
    ODJI_ANT_DIV  = 6,
    ODJI_ANT_MIMO01 = 7,
    ODJI_ANT_COMBINE = 8,
    ODJI_ANT_COUNT
} odji_ant_mode_t;

/* Demod routes. */
typedef enum {
    ODJI_ROUTE_HOST_I16 = 0, /* raw int16 I/Q -> E3T fm_cvbs_demod (default) */
    ODJI_ROUTE_HOST_I8  = 1, /* int8 I/Q -> E3T fm_cvbs_process_i8          */
    ODJI_ROUTE_AP_S8    = 2, /* AP FM-S8 phase bytes -> E3T baseband stage  */
    ODJI_ROUTE_RAW      = 3, /* capture raw I/Q to file, no live demod      */
    ODJI_ROUTE_HOST_I16_RAW = 4, /* continuous zero-copy int16 I/Q stream   */
    ODJI_ROUTE_COUNT
} odji_route_t;

typedef struct {
    uint32_t    mask;      /* RXDFE_DUMP_CTRL ant_mask */
    uint32_t    word;      /* 0/1 lane in the 64-bit DMA pair */
    uint32_t    pair_mask; /* second lane for MIMO/DIV (0 = single) */
    const char *name;
    const char *label;
} odji_ant_desc_t;

/* Parse a mode name ("auto", "ant2", "ant3", "rx0", "rx1", "mimo", "div")
 * or a decimal index.  Returns ODJI_ANT_COUNT on failure. */
odji_ant_mode_t odji_ant_parse(const char *s);
const char *odji_ant_name(odji_ant_mode_t mode);
const char *odji_ant_label(odji_ant_mode_t mode);

/* Parse "host16", "host8", "ap8", "raw" or a decimal index. */
odji_route_t odji_route_parse(const char *s);
const char *odji_route_name(odji_route_t route);
const char *odji_route_label(odji_route_t route);

/* Antenna descriptor for a mode.  g3 selects the 4-chain map; on N3 only
 * ANT2/ANT3 exist.  AUTO returns the default pair (0x0c). */
const odji_ant_desc_t *odji_ant_desc(odji_ant_mode_t mode, int g3);

uint32_t odji_ant_mask_for(odji_ant_mode_t mode, int g3);
uint32_t odji_ant_word_for(odji_ant_mode_t mode);

/* Masks to probe for AUTO selection, in scan order.  Returns count. */
int odji_ant_scan_masks(int g3, uint32_t *masks, int max_masks);

/* Selection diversity over a 2x2 int16 I/Q buffer (8 bytes per sample pair:
 * word0 = chain 0 [I,Q], word1 = chain 1 [I,Q]).  Returns 0 or 1 for the
 * stronger chain; out_pow0/out_pow1 receive the DC-removed power sums. */
int odji_div_choose(const int16_t *iq, uint32_t npairs,
                    uint64_t *out_pow0, uint64_t *out_pow1);

/* Phase-coherent equal-gain combiner for two 2x2 lanes.  The two RXDFE chains
 * share the same LO, so a 0/180-degree sign alignment is enough; this is not a
 * full per-sample MRC (which would need calibrated phase/gain per chain). */
int  odji_combine_sign(const int16_t *iq, uint32_t npairs, int32_t *out_dot);
void odji_combine_i16(const int16_t *iq, uint32_t npairs, int sign, int16_t *out_iq);

/* True if the mode is a two-lane mode (MIMO, DIV, MIMO01 or COMBINE). */
int odji_ant_is_pair(odji_ant_mode_t mode);

#endif /* ODJI_ANALOG_ROUTES_H */
