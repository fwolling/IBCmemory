#include "detector.h"
#include <stddef.h>
#include <string.h>

/* Template-matching detector for one receiver input. See detector.h and
 * receiver/README.md for the full description.
 *
 * All limits are explicit, in real milliseconds (ibc_config.h section 6).
 * The detector fits the nominal ON cores of both IDs and tolerates a short
 * trailing extension of every burst (up to 6 ms for the last one). There
 * is no automatic time-scale estimation and no skipping of arbitrary
 * ID-sized "echoes": unknown, noisy or cancelled waveforms are rejected
 * instead of guessed.
 *
 * The protocol timing comes from ibc_config.h. The tolerances and the
 * front-end effects cited below (tails, echoes, flutter, saturation) were
 * measured with protocol v1 (20 ms bursts). The recordings named below
 * were made on the prototype board during development; they are not part
 * of the published source.
 */
#define EDGE_MS ((int)IBC_DET_EDGE_MS)
#define TAIL_MS ((int)IBC_DET_TAIL_MS)
#define INTERNAL_TAIL_MS ((int)IBC_DET_INTERNAL_TAIL_MS)
#define GUARD_MS ((int)IBC_DET_GUARD_MS)
#define ANALYSE_EVERY_MS IBC_DET_ANALYSE_MS
#define CANDIDATES ((int)IBC_DET_CANDIDATES)
/* Weak contact shrinks bursts (measured 2026-11-18, blue: 10 ms bursts
 * arrive as 5.8..9 ms, 20 ms as 14..16 ms). A SINGLE ID may therefore be
 * accepted with half-covered cores: blue and red cores never overlap and
 * the OFF evidence in whole_fit() still has to hold. Joint (purple) fits
 * keep the strict limit, because stretched bursts plus echo spikes of one
 * player can half-cover the other player's cores (synthetic test). */
#define CORE_COVER_PERCENT IBC_DET_DATA_COVER_PCT
#define MARKER_COVER_PERCENT IBC_DET_MARKER_COVER_PCT
#define WEAK_COVER_PERCENT IBC_DET_WEAK_COVER_PCT
/* ...but a weakly covered fit must have QUIET gaps: weak contact shrinks
 * bursts, it does not add carrier. Fluttering strong contact (chopped ON
 * pieces) half-covered RED cores in blue-only recordings (recording blue2).
 * Measured weak blue frames leak at most 2 ms into a gap (early start). */
#define WEAK_GAP_ON_MS IBC_DET_WEAK_GAP_ON_MS
#define MAX_ECHO_MS IBC_DET_MAX_ECHO_MS
#define ECHO_SHADOW_MS 60 /* echo region after a packet, see analyse() */

typedef struct { int start; bool strict; } candidate_t; /* start: ms offset in history */
typedef struct { int a, b; } interval_t;

static unsigned on_count(const detector_t *d, int a, int b)
{
    return (unsigned)(d->prefix[b] - d->prefix[a]);
}

/* ON evidence: are all three burst cores of `id` at phase `s` covered?
 * false: at least one core is below the weak limit (no candidate).
 * *strict: every core also reaches the strict limit (purple-capable). */
static bool positive_fit(const detector_t *d, int id, int s, bool *strict)
{
    *strict = true;
    for (unsigned k = 0; k < IBC_N_BURSTS; ++k) {
        const int a = s + (int)IBC_BURST_START_MS[id][k] + EDGE_MS;
        const int b = s + (int)IBC_BURST_END_MS[id][k] - EDGE_MS;
        const unsigned n = (unsigned)(b - a);
        const unsigned high = on_count(d, a, b);
        if (high * 100U < n * WEAK_COVER_PERCENT) return false;
        const unsigned coverage = k == 0U || k + 1U == IBC_N_BURSTS ?
                                  MARKER_COVER_PERCENT : CORE_COVER_PERCENT;
        if (high * 100U < n * coverage) *strict = false;
    }
    return true;
}

/* Collect every phase on a 1 ms grid at which `id` fits (positive_fit),
 * oldest first, at most CANDIDATES. Neighbouring phases are all kept:
 * merged markers can hide a true edge by several milliseconds, so the
 * whole-signal check in whole_fit() decides between them.
 */
static int collect(const detector_t *d, int id, candidate_t *out)
{
    int n = 0;
    const int last = (int)DET_HISTORY_MS - (int)IBC_SIGNAL_MS - TAIL_MS - EDGE_MS - GUARD_MS;
    for (int s = GUARD_MS + EDGE_MS; s <= last && n < CANDIDATES; ++s) {
        bool strict;
        if (positive_fit(d, id, s, &strict)) out[n++] = (candidate_t){s, strict};
    }
    return n;
}

/* Compare the WHOLE observed region with one frame or the union of two.
 * The OFF evidence is essential: permanent carrier must never mean purple.
 * Expanded edge regions are uncertain. Short recorded echo spikes are
 * allowed in OFF cores, but at least half of the internal OFF evidence
 * must remain quiet. A finite solid pulse cannot masquerade as two IDs.
 */
enum { OFF_INTERNAL, OFF_LEADING, OFF_EDGE };

static bool off_region(const detector_t *d, int a, int b, int kind,
                       unsigned max_on, unsigned *off_ms, unsigned *quiet_ms)
{
    const unsigned high = on_count(d, a, b);
    /* Leading edge: strong contact saturates the receiver and the carrier
     * can run on straight into burst 1 (measured: 500 ms ON merged with
     * the first burst). Accept ON only as ONE run touching the frame, and
     * only for single-ID fits: a saturated run could hide another ID's
     * leading bursts, so purple still needs a quiet leading edge. */
    if (kind == OFF_LEADING)
        return high <= 1U || on_count(d, b - (int)high, b) == high;
    if (kind == OFF_EDGE) return high <= 1U;
    if (high > max_on) return false;
    *off_ms += (unsigned)(b - a);
    *quiet_ms += (unsigned)(b - a) - high;
    /* Every internal gap must be visibly quiet for at least a third of its
     * length. With strong contact the receiver flutters (chopped 10..30 ms
     * ON pieces); a gap filled completely by them is no evidence and made
     * blue-only recordings fit RED and PURPLE (recording blue2). Real gaps,
     * even with maximum stretch, keep >= 5 ms quiet. */
    if ((b - a - (int)high) * 3 < (b - a)) return false;
    if (high <= MAX_ECHO_MS) return true;
    unsigned run = 0;
    for (int t = a; t < b; ++t) {
        run = d->prefix[t + 1] != d->prefix[t] ? run + 1U : 0U;
        if (run > MAX_ECHO_MS) return false;
    }
    return true;
}

/* max_gap_on limits carrier inside each internal gap (UINT32_MAX: no limit). */
static bool whole_fit(const detector_t *d, int id0, int s0, int id1, int s1,
                      unsigned max_gap_on)
{
    interval_t seg[2U * IBC_N_BURSTS];
    int n = 0;
    const int first = id1 < 0 || s0 < s1 ? s0 : s1;
    const int last = id1 < 0 || s0 > s1 ? s0 : s1;
    const int full_lo = first - EDGE_MS - GUARD_MS;
    const int full_hi = last + (int)IBC_SIGNAL_MS + TAIL_MS + EDGE_MS + GUARD_MS;
    int lo = full_lo, hi = full_hi;
    if (id1 >= 0) {
        /* With short repetition pauses, neighbouring packets may be in
         * the outer part of this window. Validate OFF evidence only where
         * a previous/next packet from either ID cannot yet be present.
         * The ON cores of BOTH complete current frames were checked above.
         */
        const int previous_end = last - (int)IBC_MIN_PERIOD_MS + (int)IBC_SIGNAL_MS + TAIL_MS;
        const int next_start = first + (int)IBC_MIN_PERIOD_MS - EDGE_MS;
        if (previous_end > lo) lo = previous_end;
        if (next_start < hi) hi = next_start;
    }
    /* Shortcuts with the same result, cheapest tests first. Every OFF
     * region checked below lies in [lo, hi), and the fit needs >= 2 quiet
     * ms there (last line). With two IDs, the unclipped GUARD_MS before the
     * first and after the last burst are OFF_EDGE regions (<= 1 ms ON). */
    if (hi - lo < 2 || (unsigned)(hi - lo) - on_count(d, lo, hi) < 2U) return false;
    if (id1 >= 0) {
        const int a0 = s0 + (int)IBC_BURST_START_MS[id0][0];
        const int a1 = s1 + (int)IBC_BURST_START_MS[id1][0];
        const int b0 = s0 + (int)IBC_BURST_END_MS[id0][IBC_N_BURSTS - 1U];
        const int b1 = s1 + (int)IBC_BURST_END_MS[id1][IBC_N_BURSTS - 1U];
        const int start = (a0 < a1 ? a0 : a1) - EDGE_MS;
        const int end = (b0 > b1 ? b0 : b1) + TAIL_MS + EDGE_MS;
        if (lo == full_lo && on_count(d, lo, start) > 1U) return false;
        if (hi == full_hi && on_count(d, end, hi) > 1U) return false;
    }
    for (int j = 0; j < (id1 < 0 ? 1 : 2); ++j) {
        const int id = j ? id1 : id0, s = j ? s1 : s0;
        for (unsigned k = 0; k < IBC_N_BURSTS; ++k) {
            interval_t x = {
                s + (int)IBC_BURST_START_MS[id][k] - EDGE_MS,
                s + (int)IBC_BURST_END_MS[id][k] +
                    (k + 1U == IBC_N_BURSTS ? TAIL_MS : INTERNAL_TAIL_MS) + EDGE_MS
            };
            if (x.a < lo) x.a = lo;
            if (x.b > hi) x.b = hi;
            if (x.b <= x.a) continue;
            int pos = n;
            while (pos && seg[pos - 1].a > x.a) { seg[pos] = seg[pos - 1]; --pos; }
            seg[pos] = x;
            ++n;
        }
    }
    unsigned off_ms = 0, quiet_ms = 0;
    int cursor = lo;
    for (int i = 0; i < n; ++i) {
        if (seg[i].a > cursor) {
            const int kind = cursor != lo || lo != full_lo ? OFF_INTERNAL :
                             id1 < 0 ? OFF_LEADING : OFF_EDGE;
            if (!off_region(d, cursor, seg[i].a, kind, max_gap_on, &off_ms, &quiet_ms))
                return false;
        }
        if (seg[i].b > cursor) cursor = seg[i].b;
    }
    if (cursor < hi) {
        if (!off_region(d, cursor, hi, hi == full_hi ? OFF_EDGE : OFF_INTERNAL,
                        max_gap_on, &off_ms, &quiet_ms))
            return false;
    }
    return off_ms >= 4U && quiet_ms >= 2U && quiet_ms * 2U >= off_ms;
}

static uint32_t absolute_start(const detector_t *d, int offset)
{
    return d->ms - DET_HISTORY_MS + (uint32_t)offset;
}

/* A guard against a handoff must see NEW private activity from the old ID.
 * Exclude anything that could be the other ID's current, previous or next
 * packet, including the full allowed random-pause range. An echo <=6 ms
 * is not enough: require at least 8 ms of private ON-core evidence.
 */
static bool private_after(const detector_t *d, unsigned id, int s,
                          int other_s, uint32_t after_absolute)
{
    const int after = (int32_t)(after_absolute - (d->ms - DET_HISTORY_MS));
    const unsigned other = 1U - id;
    unsigned private_on = 0;
    for (unsigned k = 0; k < IBC_N_BURSTS; ++k) {
        int a = s + IBC_BURST_START_MS[id][k] + EDGE_MS;
        const int b = s + IBC_BURST_END_MS[id][k] - EDGE_MS;
        if (a < after) a = after;
        for (int t = a; t < b; ++t) {
            bool masked = false;
            for (int neighbour = -1; neighbour <= 1 && !masked; ++neighbour) {
                const int earliest = neighbour < 0 ? other_s - (int)IBC_MAX_PERIOD_MS :
                                     neighbour > 0 ? other_s + (int)IBC_MIN_PERIOD_MS : other_s;
                const int latest = neighbour < 0 ? other_s - (int)IBC_MIN_PERIOD_MS :
                                   neighbour > 0 ? other_s + (int)IBC_MAX_PERIOD_MS : other_s;
                for (unsigned j = 0; j < IBC_N_BURSTS; ++j)
                    if (t >= earliest + IBC_BURST_START_MS[other][j] - EDGE_MS &&
                        t < latest + IBC_BURST_END_MS[other][j] + TAIL_MS + EDGE_MS)
                        masked = true;
            }
            if (!masked) private_on += on_count(d, t, t + 1);
        }
    }
    return private_on >= 8U;
}

static bool compatible_phase(const detector_t *d, int id, uint32_t start);

static bool new_frame(const detector_t *d, int id, uint32_t start)
{
    return !d->have_start[id] ||
           ((int32_t)(start - d->last_start[id]) >= (int32_t)(IBC_MIN_PERIOD_MS - 4U) &&
            compatible_phase(d, id, start));
}

/* A previously confirmed packet anchors that ID's phase. A second model
 * must refer to that same packet (edge uncertainty), or a possible NEXT
 * transmission. Do not relabel its data/end pulses as a new packet start.
 */
static bool compatible_phase(const detector_t *d, int id, uint32_t start)
{
    if (!d->have_start[id]) return true;
    const int32_t delta = (int32_t)(start - d->last_start[id]);
    if (delta >= -6 && delta <= 6) return true;
    if (delta < 0) return false;
    if (d->ms - (d->last_start[id] + IBC_SIGNAL_MS) > IBC_EVIDENCE_WINDOW_MS)
        return true; /* expired phase, reacquire */
    for (unsigned n = 1U; n <= 4U; ++n)
        if (delta >= (int32_t)(n * IBC_MIN_PERIOD_MS) - 4 &&
            delta <= (int32_t)(n * IBC_MAX_PERIOD_MS) + 4) return true;
    return false;
}

static void confirm(detector_t *d, int id, int offset, uint32_t hold)
{
    const uint32_t start = absolute_start(d, offset);
    if (!new_frame(d, id, start)) return;
    d->have_start[id] = true;
    d->last_start[id] = start;
    const uint32_t end = start + IBC_SIGNAL_MS;
    const uint32_t age_ms = d->ms - end;
    const uint32_t age_samples = age_ms * (1000U / IBC_SAMPLE_US);
    d->hold[id] = age_samples < hold ? hold - age_samples : 0;
    ++d->frames[id];
    for (unsigned k = 2U; k > 0U; --k) d->vote_ms[id][k] = d->vote_ms[id][k - 1U];
    d->vote_ms[id][0] = d->ms;
    if (d->vote_n[id] < 3U) ++d->vote_n[id];
    if (!d->have_latest || (int32_t)(end - d->latest_end) >= 0) {
        d->latest_id = (uint8_t)id;
        d->latest_end = end;
        d->have_latest = true;
    }
}

/* compatible_phase() of every candidate, for the joint fits in analyse(). */
static void phase_check(const detector_t *d, const candidate_t c[2][CANDIDATES],
                        const int count[2], bool ok[2][CANDIDATES])
{
    for (int id = 0; id < 2; ++id)
        for (int i = 0; i < count[id]; ++i)
            ok[id][i] = compatible_phase(d, id, absolute_start(d, c[id][i].start));
}

static void analyse(detector_t *d, uint32_t hold)
{
    if (d->ms < IBC_SIGNAL_MS + TAIL_MS + EDGE_MS + GUARD_MS) return;
    if (d->raw_level && d->raw_run >= (IBC_SIGNAL_MS + TAIL_MS) * 1000U / IBC_SAMPLE_US)
        return;
    d->prefix[0] = 0;
    for (unsigned i = 0; i < DET_HISTORY_MS; ++i) {
        const unsigned p = (d->history_pos + i) % DET_HISTORY_MS;
        d->prefix[i + 1U] = d->prefix[i] + d->history[p];
    }
    if (d->prefix[DET_HISTORY_MS] == 0U ||
        d->prefix[DET_HISTORY_MS] == DET_HISTORY_MS) return;
    candidate_t c[2][CANDIDATES];
    const int count[2] = {collect(d, 0, c[0]), collect(d, 1, c[1])};

    /* Singles do not create purple just because two old holds coexist; with
     * IBC_PURPLE_VOTE_COUNT > 0, purple needs repeated recent confirmations
     * of both IDs (purple_vote()). */
    for (int id = 0; id < 2; ++id) {
        for (int i = 0; i < count[id]; ++i) {
            const int s = c[id][i].start;
            const unsigned max_gap_on = c[id][i].strict ? UINT32_MAX : WEAK_GAP_ON_MS;
            /* Echo shadow (recording all25_red, 2026-11-21): ~30 ms after the
             * last burst the receiver often emits an 8..11 ms echo. Together
             * with the other ID's own bursts (its data + end burst, or echo +
             * its NEXT start + data) that spells the opposite colour as a
             * WEAK fit: red-only touches showed 1.2 s of false blue. A weak
             * single fit may therefore not start inside the other ID's
             * confirmed packet or its echo region. Strict fits and joint
             * (purple) fits are unaffected. Replay: false blue 1.2 -> 0 s,
             * no losses in any other recording. */
            const unsigned other = 1U - (unsigned)id;
            if (!c[id][i].strict && d->have_start[other]) {
                const int32_t delta = (int32_t)(absolute_start(d, s) - d->last_start[other]);
                if (delta > -(int32_t)IBC_SIGNAL_MS &&
                    delta < (int32_t)(IBC_SIGNAL_MS + ECHO_SHADOW_MS)) continue;
            }
            if (new_frame(d, id, absolute_start(d, s)) &&
                whole_fit(d, id, s, -1, 0, max_gap_on)) {
                if (!d->both_hold && d->have_latest && d->latest_id != (unsigned)id &&
                    d->hold[d->latest_id]) {
                    d->transition_id = d->latest_id;
                    d->transition_ms = d->ms;
                    d->have_transition = true;
                }
                confirm(d, id, s, hold);
                d->single_end[id] = absolute_start(d, s) + IBC_SIGNAL_MS;
                d->have_single[id] = true;
            }
        }
    }

    /* Joint fits: every pair of strict candidates, blue first, in start
     * order. Pairs that cannot pass are skipped before testing, with the
     * same result. After a long carrier run nearly every phase fits (64 x 64
     * pairs per analysis); testing them one by one took longer than real
     * time and the decoder fell behind by up to 0.7 s (game session,
     * 2026-12-02). Candidates are sorted by start (collect()), so the
     * partners within max_delta form one range. */
    const int max_delta = (int)(IBC_SIGNAL_MS - IBC_DATA_MS);
    bool phase_ok[2][CANDIDATES];
    phase_check(d, c, count, phase_ok);
    int r_first = 0;
    for (int b = 0; b < count[0]; ++b) {
        const int sb = c[0][b].start;
        while (r_first < count[1] && c[1][r_first].start < sb - max_delta) ++r_first;
        if (!c[0][b].strict || !phase_ok[0][b]) continue;
        /* Every pair window of this blue phase lies in [lo, hi), and
         * whole_fit() needs 2 quiet ms in its window. */
        const int lo_min = sb - max_delta - EDGE_MS - GUARD_MS;
        const int hi_max = sb + max_delta + (int)IBC_SIGNAL_MS + TAIL_MS + EDGE_MS + GUARD_MS;
        const int lo = lo_min > 0 ? lo_min : 0;
        const int hi = hi_max < (int)DET_HISTORY_MS ? hi_max : (int)DET_HISTORY_MS;
        if ((unsigned)(hi - lo) - on_count(d, lo, hi) < 2U) continue;
        for (int r = r_first; r < count[1] && c[1][r].start <= sb + max_delta; ++r) {
            /* Require actually overlapping COMPLETE packet intervals, by
             * at least one unit (max_delta). A sequential handoff is not
             * joint proof. */
            if (!c[1][r].strict || !phase_ok[0][b] || !phase_ok[1][r]) continue;
            const int sr = c[1][r].start;
            const uint32_t end = absolute_start(d, sb > sr ? sb : sr) + IBC_SIGNAL_MS;
            const uint32_t starts[2] = {absolute_start(d, sb), absolute_start(d, sr)};
            if (d->have_pair) {
                if ((int32_t)(end - d->last_pair_end) < 0) continue;
                bool fresh = false;
                for (unsigned id = 0; id < 2U; ++id)
                    fresh |= (int32_t)(starts[id] - d->last_pair_start[id]) >=
                             (int32_t)(IBC_MIN_PERIOD_MS - 4U);
                if (!fresh) continue;
            }
            if (!whole_fit(d, 0, sb, 1, sr, UINT32_MAX)) continue;
            d->have_pair = true;
            d->last_pair_end = end;
            for (unsigned id = 0; id < 2U; ++id) d->last_pair_start[id] = starts[id];
            ++d->pair_observations;
            if (!d->both_hold) {
                if (d->pending_pair && end - d->pending_pair_end > IBC_EVIDENCE_WINDOW_MS)
                    d->pending_pair = false;
                if (!d->pending_pair) {
                    /* A handoff can concatenate old/new pulses into one
                     * apparent joint packet. Require renewed proof from
                     * the PREVIOUS colour before upgrading it to purple.
                     * A first joint observation may have no old colour.
                     */
                    uint8_t guard = 0;
                    if (IBC_PAIR_CONFIRMATIONS > 1U) guard = 3U;
                    else if (d->have_transition &&
                             d->ms - d->transition_ms <= IBC_EVIDENCE_WINDOW_MS)
                        guard = (uint8_t)(1U << d->transition_id);
                    else if (d->have_latest && d->hold[d->latest_id])
                        guard = (uint8_t)(1U << d->latest_id);
                    d->pending_guard = guard;
                    d->pending_pair = guard != 0U;
                    d->pending_pair_end = end;
                    for (unsigned id = 0; id < 2U; ++id) d->pending_start[id] = starts[id];
                    if (guard) continue;
                } else {
                    bool repeated = true;
                    const int offsets[2] = {sb, sr};
                    for (unsigned id = 0; id < 2U; ++id) {
                        const unsigned other = 1U - id;
                        const uint32_t after = d->pending_start[other] + IBC_BURST_END_MS[other][1];
                        if ((d->pending_guard & (1U << id)) &&
                            !private_after(d, id, offsets[id], offsets[other], after))
                            repeated = false;
                    }
                    if (!repeated) continue;
                }
            }
            d->pending_pair = false;
            confirm(d, 0, sb, hold);
            confirm(d, 1, sr, hold);
            d->both_hold = d->hold[0] < d->hold[1] ? d->hold[0] : d->hold[1];
            ++d->pairs;
            phase_check(d, c, count, phase_ok);   /* confirm() moved the phases */
        }
    }
}

void detector_reset(detector_t *d)
{
    memset(d, 0, sizeof(*d));
}

static void raw_sample(detector_t *d, bool signal)
{
    d->raw_on += signal;
    if (!d->raw_initialized) {
        d->raw_initialized = true;
        d->raw_level = signal;
        d->raw_run = 1;
    } else if (signal == d->raw_level) {
        if (d->raw_run < UINT32_MAX) ++d->raw_run;
    } else {
        uint32_t *min = d->raw_level ? &d->raw_min_on : &d->raw_min_off;
        uint32_t *max = d->raw_level ? &d->raw_max_on : &d->raw_max_off;
        if (!*min || d->raw_run < *min) *min = d->raw_run;
        if (d->raw_run > *max) *max = d->raw_run;
        if (d->raw_run * (uint64_t)IBC_SAMPLE_US < 5000U) {
            if (d->raw_level) ++d->raw_short_on; else ++d->raw_short_off;
        }
        ++d->raw_edges;
        d->raw_level = signal;
        d->raw_run = 1;
    }
}

/* Saturation hold freeze (IBC_SAT_FREEZE_MAX_MS, 0 = off; enabled by
 * default). With firm contact the receiver output often runs into
 * 0.7..1.0 s of continuous carrier right after a valid frame, or flutters
 * (chopped 10..40 ms ON pieces with 0.1..2 ms gaps), mostly on GPIO42
 * (recording red1, recording blue2). That swallows 2..3 frames, so the LED
 * blinked off although the player kept touching. Nothing can be decoded
 * there; this is activity but NOT fresh identity evidence. While
 * >= SAT_DENSE_PERCENT of the last SAT_WINDOW_MS carry carrier, the
 * remaining hold time is frozen, for at most SAT_FREEZE_MAX_MS per episode
 * (GPIO42 latches for 0.7..3.4 s, often ~2.5 s, recording blue3).
 * It never creates a colour and affects SINGLE IDs only.
 * Purple always expires and is never renewed by density alone.
 */
#define SAT_WINDOW_MS IBC_SAT_WINDOW_MS
#define SAT_DENSE_PERCENT IBC_SAT_DENSE_PERCENT
#define SAT_FREEZE_MAX_MS IBC_SAT_FREEZE_MAX_MS
_Static_assert(SAT_WINDOW_MS < DET_HISTORY_MS, "window must fit the history");

/* Purple vote (IBC_PURPLE_VOTE_COUNT, 2026-11-23). With the 10 ms protocol
 * purple from joint fits was slow although the bursts arrive at full length
 * (9..12 ms): recording all25_10ms_purple, median 0.56 s, p90 2.9 s, R1M1
 * alternated red/blue for 6.7 s. A joint fit must pass the phase, overlap,
 * whole-signal and handoff checks for both bands at once; most attempts
 * fail there. Strongly saturated blue also formed sporadic joint fits
 * (recording all25_10ms_tapseq, R1M1: 0.8 s false purple). Purple now needs
 * repeated evidence of both bands instead: each confirmed at least
 * IBC_PURPLE_VOTE_COUNT times within IBC_PURPLE_VOTE_MS, from single
 * packets or joint fits. Replay, 2 votes in
 * 800 ms: 10 ms purple median 0.56 -> 0.47 s, p90 2.9 -> 1.9 s; false purple
 * in the single-colour 10 ms recordings 1.4 -> 0.8 s (only in a phase where
 * many fields were touched at once); none in the 20 ms recordings. One vote
 * was faster but turned sporadic false singles into up to 7 s false purple.
 * A hold must still run, so quiet release clears purple as well. */
static bool purple_vote(const detector_t *d, unsigned id)
{
    const unsigned k = IBC_PURPLE_VOTE_COUNT > 0U ? IBC_PURPLE_VOTE_COUNT - 1U : 0U;
    return d->vote_n[id] >= IBC_PURPLE_VOTE_COUNT &&
           d->ms - d->vote_ms[id][k] <= IBC_PURPLE_VOTE_MS;
}

uint8_t detector_feed(detector_t *d, bool signal, uint32_t hold_samples)
{
    ++d->now;
    raw_sample(d, signal);
    /* Quiet release: while a player touches, carrier arrives at least every
     * packet period (IBC_MAX_PERIOD_MS), even when packets are unreadable
     * (saturation/flutter). No carrier at all for IBC_QUIET_RELEASE_MS means
     * the player has left, so clear the display instead of waiting for the
     * full hold time. Replay of all 2026-11-20/21 recordings: 250 ms halves
     * the release delay (about 480 -> 240 ms) with no additional dropouts. */
    d->quiet_samples = signal ? 0U : d->quiet_samples + 1U;
    if (IBC_QUIET_RELEASE_MS > 0U &&
        d->quiet_samples >= IBC_QUIET_RELEASE_MS * 1000U / IBC_SAMPLE_US)
        d->hold[0] = d->hold[1] = d->both_hold = 0;
    const bool frozen = SAT_FREEZE_MAX_MS > 0U && d->dense_on * 100U >= SAT_WINDOW_MS * SAT_DENSE_PERCENT &&
                        d->freeze_ms <= SAT_FREEZE_MAX_MS;
    if (!frozen) {
        for (unsigned id = 0; id < 2; ++id) if (d->hold[id]) --d->hold[id];
    }
    /* Joint proof always expires, including during saturation. */
    if (d->both_hold) --d->both_hold;
    d->sub_on += signal;
    if (++d->sub_samples == 1000U / IBC_SAMPLE_US) {
        const uint8_t bit = d->sub_on * 2U >= d->sub_samples;
        const unsigned old = (d->history_pos + DET_HISTORY_MS - SAT_WINDOW_MS) % DET_HISTORY_MS;
        d->dense_on = (uint16_t)(d->dense_on + bit - d->history[old]);
        d->history[d->history_pos] = bit;
        d->history_pos = (d->history_pos + 1U) % DET_HISTORY_MS;
        const bool dense = d->dense_on * 100U >= SAT_WINDOW_MS * SAT_DENSE_PERCENT;
        d->freeze_ms = dense ? d->freeze_ms + 1U : 0U;
        d->sub_samples = d->sub_on = 0;
        ++d->ms;
        if (d->ms % ANALYSE_EVERY_MS == 0U) analyse(d, hold_samples);
    }
    if (IBC_PURPLE_VOTE_COUNT > 0U) {
        if ((d->hold[0] || d->hold[1]) && purple_vote(d, 0U) && purple_vote(d, 1U))
            return DET_BLUE | DET_RED;
    } else if (d->both_hold) {
        return DET_BLUE | DET_RED;
    }
    /* Sticky single colour (2026-11-21): when two bands arrive, their packets
     * are first confirmed one by one, so "latest colour" flickered
     * red/blue/red for ~0.2 s before purple. Keep the displayed colour while
     * it is still being received (confirmed within one max packet period
     * plus IBC_STICKY_COLOUR_MS); switch only when it stopped. Replay: B<->R
     * flicker before purple 23 -> 2 (recording all25_purple2), purple timing and
     * all single-colour recordings unchanged. Simulated handoff red->blue on
     * the same module: median +3 ms, 90 % within 150 ms, max unchanged. */
    unsigned id = d->latest_id;
    if (IBC_STICKY_COLOUR_MS > 0U && d->hold[0] && d->hold[1] && d->have_shown &&
        d->have_start[d->shown_id] &&
        d->ms - (d->last_start[d->shown_id] + IBC_SIGNAL_MS) <=
            IBC_MAX_PERIOD_MS + IBC_STICKY_COLOUR_MS)
        id = d->shown_id;
    else if (!d->hold[id])
        id = 1U - id;
    if (!d->hold[id]) { d->have_shown = false; return 0; }
    d->shown_id = (uint8_t)id;
    d->have_shown = true;
    return (uint8_t)(1U << id);
}
