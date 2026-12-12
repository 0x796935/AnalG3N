/* tg_shm.h - AnalG3N: the ring s2_tg_radio (FAST preset radio front end) writes and s2_sdr_daemon reads.
 * Plain C types only: the daemon is built -nostdinc. One writer (s2_tg_radio), one reader (the daemon), except
 * `locked`, which the daemon writes (a picture is decoded: tinkerglass's offset estimator may learn).
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TG_SHM_H
#define TG_SHM_H

#define TG_SHM_PATH    "/tmp/odji-tg-ring.bin"
#define TG_SHM_MAGIC   0x31524754u       /* "TGR1" */
#define TG_SHM_VERSION 1u
#define TG_SHM_HDR     4096u
#define TG_RING        (4u << 20)        /* 4 MiB: 0.27 s at 15.36 MS/s */

enum { TG_ST_STARTING = 0, TG_ST_STREAMING = 1, TG_ST_FAILED = 2, TG_ST_STOPPED = 3 };

typedef struct {
    volatile unsigned int magic, version, hdr_size, ring_size;
    volatile unsigned int seq;                   /* futex word: bumped after every frame */
    volatile unsigned int alive;                 /* bumped once a second while streaming */
    volatile unsigned long long wr;              /* bytes written since the stream began (ring position = wr % ring) */
    volatile unsigned int stream_id;             /* a new stream (process start) */
    volatile unsigned int state;                 /* TG_ST_* */
    volatile unsigned int mhz;
    volatile int signal_db, gain;
    volatile unsigned int frames, lost_total, ring_lost, pauses, restarts;
    volatile unsigned int ant, ant_pct[4];       /* antenna of the last frame; all four: each one's share of power */
    volatile unsigned int locked;                /* daemon -> radio: the decoder has a picture */
} tg_shm_t;

#endif
