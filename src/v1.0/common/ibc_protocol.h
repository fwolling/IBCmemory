#pragma once
#include <stdint.h>
#include "ibc_config.h"

/* Values derived from ibc_config.h. Do not configure here.
 * Both IDs have the same packet length and exactly ONE occupied data slot,
 * so both send the same amount of carrier per packet.
 */
#define IBC_SAMPLE_US (1000000U / IBC_SAMPLE_HZ)               /* receiver sample period, us */
#define IBC_SLOT_MS (IBC_DATA_MS + IBC_GAP_MS)                 /* length of one data slot */
#define IBC_DATA1_MS (IBC_MARKER_MS + IBC_GAP_MS)              /* start of data slot 1 */
#define IBC_DATA2_MS (IBC_DATA1_MS + IBC_SLOT_MS)              /* start of data slot 2 */
#define IBC_END_MARKER_MS (IBC_DATA1_MS + 2U * IBC_SLOT_MS)    /* start of the end marker */
#define IBC_SIGNAL_MS (IBC_END_MARKER_MS + IBC_MARKER_MS)      /* first ON .. last ON */
#define IBC_FRAME_MS (IBC_SIGNAL_MS + IBC_GAP_MS)              /* packet including its final gap */
#define IBC_MIN_PERIOD_MS (IBC_FRAME_MS + IBC_PAUSE_MIN_MS)    /* packet start to next packet start */
#define IBC_MAX_PERIOD_MS (IBC_FRAME_MS + IBC_PAUSE_MAX_MS)
#define IBC_N_BURSTS 3U
#define IBC_ID_BLUE 0U
#define IBC_ID_RED 1U

/* Absolute ON intervals per ID in ms from the packet start, end exclusive.
 * All other times are OFF. Index: [IBC_ID_BLUE / IBC_ID_RED][burst].
 * Default RED: 0..10, 20..30, 60..70. BLUE: 0..10, 40..50, 60..70.
 * The 80 ms frame ends with 10 ms OFF.
 */
static const uint16_t IBC_BURST_START_MS[2][IBC_N_BURSTS] = {
    {0, IBC_DATA2_MS, IBC_END_MARKER_MS},
    {0, IBC_DATA1_MS, IBC_END_MARKER_MS}
};
static const uint16_t IBC_BURST_END_MS[2][IBC_N_BURSTS] = {
    {IBC_MARKER_MS, IBC_DATA2_MS + IBC_DATA_MS, IBC_SIGNAL_MS},
    {IBC_MARKER_MS, IBC_DATA1_MS + IBC_DATA_MS, IBC_SIGNAL_MS}
};

_Static_assert(IBC_MARKER_MS >= 10U && IBC_MARKER_MS <= 60U, "Marker range: 10..60 ms");
_Static_assert(IBC_DATA_MS >= 10U && IBC_DATA_MS <= 40U, "Data range: 10..40 ms");
_Static_assert(IBC_GAP_MS >= 10U && IBC_GAP_MS <= 60U, "Gap range: 10..60 ms");
_Static_assert(IBC_SAMPLE_HZ == 2000U || IBC_SAMPLE_HZ == 5000U || IBC_SAMPLE_HZ == 10000U,
               "Supported sampling: 2000, 5000 or 10000 Hz");
_Static_assert(1000U % IBC_SAMPLE_US == 0U, "Samples must divide 1 ms");
_Static_assert(IBC_PAUSE_MIN_MS <= IBC_PAUSE_MAX_MS && IBC_MAX_PERIOD_MS <= 2000U,
               "Invalid random-pause range");
/* At pause == IBC_SLOT_MS (with marker == data), bursts of two consecutive
 * packets of one ID spell the other ID, e.g. a RED end marker plus the next
 * RED start marker and data burst look like BLUE (receiver README,
 * section 8). Stay clear of it by more than the detector tolerances. */
_Static_assert(IBC_PAUSE_MIN_MS >= IBC_SLOT_MS + 20U,
               "Random pause too short: two packets of one ID can alias as the other ID");
_Static_assert(IBC_PAIR_CONFIRMATIONS == 1U || IBC_PAIR_CONFIRMATIONS == 2U,
               "Choose 1 or 2 pair confirmations");
_Static_assert(IBC_EVIDENCE_WINDOW_MS >= IBC_SIGNAL_MS + 20U && IBC_EVIDENCE_WINDOW_MS <= 2000U,
               "History must fit at least a complete packet");
_Static_assert(IBC_DET_ANALYSE_MS >= 1U, "Analysis interval must be positive");
_Static_assert(IBC_PURPLE_VOTE_COUNT <= 3U, "Purple vote: 0 (off) .. 3 confirmations");
_Static_assert(IBC_PURPLE_VOTE_COUNT == 0U || IBC_PURPLE_VOTE_MS >= IBC_MAX_PERIOD_MS,
               "Purple vote window shorter than one packet period");
