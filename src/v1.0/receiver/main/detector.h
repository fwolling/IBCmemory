#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "ibc_protocol.h"

/* Detector output bits; both set = purple (both wristbands at once). */
#define DET_BLUE 0x01U
#define DET_RED  0x02U
#define DET_N_IDS 2U
/* Length of the 1 ms history: the evidence window, but at least two
 * complete packets plus margin. */
#define DET_HISTORY_MS (2U * IBC_SIGNAL_MS + 40U > IBC_EVIDENCE_WINDOW_MS ? \
                        2U * IBC_SIGNAL_MS + 40U : IBC_EVIDENCE_WINDOW_MS)

/* State of the detector for ONE receiver input. Platform independent (also
 * used by the host tools); zero-initialize, or use detector_reset().
 * Indices [0] / [1] are IBC_ID_BLUE / IBC_ID_RED.
 */
typedef struct {
    /* Time base and 1 ms history */
    uint32_t now, ms;               /* samples fed / complete milliseconds */
    uint16_t sub_samples, sub_on;   /* samples and carrier samples in the current ms */
    uint16_t history_pos;           /* ring index of the oldest ms in history[] */
    uint8_t history[DET_HISTORY_MS];   /* 1 = carrier in at least half of that ms */
    uint16_t prefix[DET_HISTORY_MS + 1U]; /* prefix sums of history, rebuilt per analysis */

    /* Remaining display time in samples */
    uint32_t hold[DET_N_IDS], both_hold;

    /* Confirmed packets (absolute ms of the packet start) */
    uint32_t last_start[DET_N_IDS], last_pair_end;
    bool have_start[DET_N_IDS], have_pair;
    uint32_t frames[DET_N_IDS], pairs; /* statistics: confirmed packets / pairs */

    /* Purple confirmation and handoff protection */
    uint32_t pair_observations, pending_pair_end;
    bool pending_pair;
    uint32_t last_pair_start[DET_N_IDS], pending_start[DET_N_IDS];
    uint8_t pending_guard, transition_id;
    uint32_t transition_ms;
    bool have_transition;
    uint32_t single_end[DET_N_IDS];
    bool have_single[DET_N_IDS];
    uint8_t latest_id;              /* ID of the most recently ending confirmed packet */
    uint32_t latest_end;
    bool have_latest;

    /* Raw-signal statistics for diagnostics (in samples) */
    uint32_t raw_on, raw_edges, raw_run, raw_short_on, raw_short_off;
    uint32_t raw_min_on, raw_min_off, raw_max_on, raw_max_off;
    bool raw_level, raw_initialized;

    /* Saturation freeze, quiet release and sticky colour */
    uint16_t dense_on;      /* ON ms within the last SAT_WINDOW_MS */
    uint32_t freeze_ms;     /* how long the current dense episode lasts */
    uint32_t quiet_samples; /* samples since the last carrier sample */
    uint8_t shown_id;       /* single colour currently displayed */
    bool have_shown;

    /* Purple vote: d->ms of the latest confirmations per ID, newest first */
    uint32_t vote_ms[DET_N_IDS][3];
    uint8_t vote_n[DET_N_IDS];
} detector_t;

void detector_reset(detector_t *d);

/* Feed EXACTLY one sample every IBC_SAMPLE_US. signal = true while carrier
 * is present; the input polarity is handled by the caller (main.c,
 * tools/replay_detector.c). hold_samples = display hold time in samples.
 * Every IBC_DET_ANALYSE_MS of signal this call also runs the template fit,
 * so it must be called from a task, never from the sampling interrupt.
 * Returns the colour to display now: 0, DET_BLUE, DET_RED or
 * DET_BLUE | DET_RED (purple).
 */
uint8_t detector_feed(detector_t *d, bool signal, uint32_t hold_samples);
