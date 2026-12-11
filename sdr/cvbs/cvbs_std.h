/* cvbs_std.h - composite video standards as analog FPV cameras emit them (SMPTE 170M, ITU-R BT.470/1700).
 *
 * Field geometry (one convention for both standards, checked on a real Mobula8 525i capture):
 *   G     = H edge (50 % falling) of field line 0, on the H grid of the field.
 *   par   = 0 if the field's broad V pulses start on a line boundary, 1 if they start mid-line.
 *   first broad pulse edge  = G + (vs_line - par/2) * L
 *   output row r            = field line first_active + r; frame row = 2r + par (interlaced)
 *   next field G            = G + (field_lines + (interlaced && par == 0)) * L
 * Times in microseconds from the H edge. */
#ifndef CVBS_STD_H
#define CVBS_STD_H

typedef struct {
    int    id;              /* CVBS_NTSC / CVBS_PAL */
    double fh;              /* line rate, Hz */
    int    field_lines;     /* lines per field without the interlace half line (262 / 312) */
    int    first_active;    /* field line of output row 0 */
    int    active_rows;     /* output rows per field */
    int    vs_line;         /* field line where the broad pulses start (par 0) */
    int    broad_n;         /* broad half-line pulses per field */
    double fsc;             /* colour subcarrier, Hz */
    double burst_us0, burst_us1;
    double act_us0, act_us; /* active window -> 640 px */
    double span_ratio;      /* (white - blank) / (blank - sync tip) */
    double burst_amp;       /* burst amplitude / (white - blank) */
    int    comb_d;          /* line distance with inverted chroma: NTSC 1, PAL 2 */
} cvbs_std_t;

static const cvbs_std_t CVBS_STD_NTSC_M = {
    1, 4.5e6 / 286.0, 262, 20, 240, 3, 6, 315e6 / 88.0,
    5.6, 7.6, 9.4, 52.66, 2.5, 0.20, 1
};
static const cvbs_std_t CVBS_STD_PAL_BG = {
    2, 15625.0, 312, 22, 288, 0, 5, 4433618.75,
    5.8, 7.8, 10.4, 51.95, 700.0 / 300.0, 150.0 / 700.0, 2
};

#endif
