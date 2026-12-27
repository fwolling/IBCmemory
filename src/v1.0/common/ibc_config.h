#pragma once

/* =====================================================================
 * IBC configuration, shared by the transmitter (wristband) and the
 * receiver (game board) firmware. Both projects include this one file,
 * so the protocol timing can never differ between them.
 *
 * After changing section 1, rebuild and reflash ALL wristbands AND the
 * receiver. All times are in milliseconds unless stated otherwise.
 * ===================================================================== */

/* ---------------------------------------------------------------------
 * 1. PACKET FORMAT (transmitter and receiver)
 *
 * Four logical slots, exactly THREE carrier bursts per packet:
 *
 *   start marker | data slot 1 | data slot 2 | end marker | final gap
 *
 * Marker: ON(IBC_MARKER_MS) + OFF(IBC_GAP_MS).
 * Data slot "1": ON(IBC_DATA_MS) + OFF(IBC_GAP_MS);
 * data slot "0": OFF(IBC_DATA_MS + IBC_GAP_MS).
 * ID = data word: RED = 10, BLUE = 01.
 *
 * Default (all 10 ms), absolute ON intervals in ms:
 *   RED  0..10, 20..30, 60..70
 *   BLUE 0..10, 40..50, 60..70
 * followed by 10 ms OFF (frame = 80 ms). IBC_MARKER_MS changes the
 * start AND the end marker, e.g. 15 gives ON15 + OFF10 for both.
 *
 * Before 2026-11-23 the default was 20 ms everywhere with a 60..70 ms
 * pause ("protocol v1"). All recordings in receiver/rec/ use v1; replay
 * them with -DIBC_MARKER_MS=20 -DIBC_DATA_MS=20 -DIBC_GAP_MS=20
 * -DIBC_PAUSE_MIN_MS=60 -DIBC_PAUSE_MAX_MS=70 (receiver/tools/README.md).
 * ------------------------------------------------------------------- */
#ifndef IBC_MARKER_MS
#define IBC_MARKER_MS             10U
#endif
#ifndef IBC_DATA_MS
#define IBC_DATA_MS               10U
#endif
#ifndef IBC_GAP_MS
#define IBC_GAP_MS                10U
#endif
/* ADDITIONAL random pause after the complete frame (including its final
 * gap). Drawn anew and independently for every packet (1 ms steps), so
 * two wristbands never stay locked to each other.
 * Design rule: the pause is at least half a frame (here 40 ms for the
 * 80 ms frame), so period = 120..130 ms.
 * Hard limit (checked in ibc_protocol.h): at a pause of one data slot
 * (IBC_DATA_MS + IBC_GAP_MS) two consecutive packets of one ID contain
 * the pattern of the other ID, so the pause must stay at least 20 ms
 * above that (see receiver/README.md, section 8).
 * Other ranges need decoder tests; longer pauses cost reaction time.
 */
#ifndef IBC_PAUSE_MIN_MS
#define IBC_PAUSE_MIN_MS          40U
#endif
#ifndef IBC_PAUSE_MAX_MS
#define IBC_PAUSE_MAX_MS          50U
#endif

/* ---------------------------------------------------------------------
 * 2. TRANSMITTER (wristband, ESP32-C6)
 * ------------------------------------------------------------------- */
#define IBC_CARRIER_FREQUENCY_HZ  125000U /* carrier during every ON burst */
#define IBC_CARRIER_DUTY_CYCLE    0.50f
#define IBC_TX_GPIO               21      /* carrier output to the electrode */
#define IBC_RED_LED_GPIO          0       /* team colour LEDs on the band */
#define IBC_BLUE_LED_GPIO         1
#define IBC_TEST_CONTINUOUS_CARRIER 0     /* 1 = hardware test: permanent carrier, no packets */

/* ---------------------------------------------------------------------
 * 3. RECEIVER: SAMPLING AND DETECTION
 * ------------------------------------------------------------------- */
/* GPIO sampling rate of every receiver input (hardware timer polling, not
 * GPIO edge interrupts). 5000 Hz = one sample every 200 us.
 * Also tested: 2000 and 10000 Hz. */
#ifndef IBC_SAMPLE_HZ
#define IBC_SAMPLE_HZ             5000U
#endif
#define IBC_EVIDENCE_WINDOW_MS    500U /* signal history considered, NOT a fixed waiting time */
#define IBC_DISPLAY_HOLD_MS       600U /* a colour stays on this long after its last valid packet */
#define IBC_QUIET_RELEASE_MS      250U /* clear at once after this long without any carrier; 0 = off */
#define IBC_STICKY_COLOUR_MS      40U  /* against red/blue flicker before purple; 0 = off */
/* 1 = default: purple needs one matching joint observation; the protection
 *     against a colour handoff stays active.
 * 2 = more cautious: both IDs must re-confirm new private activity;
 *     purple detection can then take considerably longer than 500 ms.
 * The same observation is never counted twice as a confirmation.
 */
#ifndef IBC_PAIR_CONFIRMATIONS
#define IBC_PAIR_CONFIRMATIONS    1U
#endif
/* Purple vote: purple is shown while EACH band was confirmed at least
 * IBC_PURPLE_VOTE_COUNT times within the last IBC_PURPLE_VOTE_MS (single
 * packets or joint pair fits; every confirmed packet counts once). A single
 * joint fit alone no longer shows purple. 0 = off: purple only from joint
 * pair fits (behaviour before 2026-11-23). Measured on the 10 ms recordings,
 * see receiver README, section 13. */
#ifndef IBC_PURPLE_VOTE_COUNT
#define IBC_PURPLE_VOTE_COUNT     2U
#endif
#define IBC_PURPLE_VOTE_MS        800U

/* ---------------------------------------------------------------------
 * 4. RECEIVER: OPERATING MODE AND SERIAL OUTPUT
 * ------------------------------------------------------------------- */
/* 1 = memory game: the game drives the LEDs and prints its events
 *     (including TIMER_EVENT lines) as log text at 115200 baud.
 * 0 = test mode: the LEDs show the detection of every field. */
#ifndef IBC_GAME_MODE
#define IBC_GAME_MODE             1
#endif
/* Test mode only. 1 = A5/5C binary stream for tools/plot_live.py;
 * 0 = human-readable diagnostic text once per second.
 * plot_live.py reads IBC_SAMPLE_HZ and IBC_STREAM_BAUD from this file
 * (override with --hz / --baud). */
#ifndef IBC_RX_BINARY_STREAM
#define IBC_RX_BINARY_STREAM      (!IBC_GAME_MODE)
#endif
#define IBC_STREAM_BAUD           460800
/* Game mode only (game and colour display). 1 = while tools/plot_live.py
 * asks for it, the receiver also sends the signal stream (compact A5 5D
 * packets) between the log lines, at the console baud rate (115200). Other
 * serial readers (monitor, timer display) get plain log text as before.
 * 0 = never. */
#ifndef IBC_GAME_STREAM
#define IBC_GAME_STREAM           1
#endif

/* ---------------------------------------------------------------------
 * 5. RECEIVER: HARDWARE (ESP32-S3)
 * Order of the inputs = field number = order of the LED blocks.
 * ------------------------------------------------------------------- */
#define IBC_RX_GPIO_LIST          {5, 4, 42, 2, 1, 16, 17, 18, 21, 39, 46, 45, 38, 41, 40, 10, 9, 8, 7, 6, 11, 12, 13, 14, 15}
#define IBC_RX_ACTIVE_LOW         1  /* 1: LOW = carrier present; 0: HIGH = carrier present */
#define IBC_RX_PULLUP             0  /* 1: enable the internal pull-up on every receiver input */
#define IBC_LED_GPIO              47 /* WS2812 data line */
#define IBC_LEDS_PER_RX           11 /* LEDs per field */
#define IBC_LED_LEVEL             64 /* test mode brightness, 0..255 */

/* ---------------------------------------------------------------------
 * 6. RECEIVER: ADVANCED DETECTOR TOLERANCES
 * Only change these based on real recordings (tools/replay_detector.c).
 * Percent values = minimum share of carrier samples in the inner part
 * ("core") of a burst. Joint (purple) fits always use the strict limits.
 * ------------------------------------------------------------------- */
#define IBC_DET_EDGE_MS           1U  /* edge uncertainty: cores shrink, allowed ON regions grow by this */
#define IBC_DET_TAIL_MS           6U  /* allowed trailing extension of the LAST burst */
#define IBC_DET_INTERNAL_TAIL_MS  2U  /* allowed trailing extension of the first two bursts */
#define IBC_DET_GUARD_MS          2U  /* quiet margin checked before and after a packet */
#define IBC_DET_ANALYSE_MS        10U /* run the template fit every N ms of signal */
#define IBC_DET_CANDIDATES        64U /* max phase candidates per ID and analysis, oldest first */
#define IBC_DET_DATA_COVER_PCT    80U /* strict fit: data burst core */
#define IBC_DET_MARKER_COVER_PCT  (IBC_MARKER_MS == IBC_DATA_MS ? 80U : 95U) /* strict fit: marker core */
#define IBC_DET_WEAK_COVER_PCT    50U /* weak fit (single ID only): every core */
#define IBC_DET_WEAK_GAP_ON_MS    2U  /* weak fit: max carrier ms inside each internal gap */
#define IBC_DET_MAX_ECHO_MS       6U  /* longest carrier run tolerated inside a gap (echo spike) */
/* Saturation freeze. Under a dense, undecodable signal (>= IBC_SAT_DENSE_PERCENT
 * of the last IBC_SAT_WINDOW_MS carry carrier) the remaining hold time of an
 * ALREADY shown single colour is frozen for at most IBC_SAT_FREEZE_MAX_MS per
 * episode. It never creates a colour; purple always expires. 0 = off. */
#define IBC_SAT_FREEZE_MAX_MS     4000U
#define IBC_SAT_WINDOW_MS         60U
#define IBC_SAT_DENSE_PERCENT     70U

/* ---------------------------------------------------------------------
 * 7. GAME (only with IBC_GAME_MODE 1)
 * Defaults follow the earlier NFC-chip version of this memory game.
 * Field number = position in IBC_RX_GPIO_LIST, 1..25, row by row.
 * A new game is started with the mode button (GAME_BUTTON_GPIO) or the
 * reset button of the receiver.
 * ------------------------------------------------------------------- */
#define GAME_MODULES_PER_ROW            5U
/* Fields without a working receiver stay dark and are never needed.
 * Bit (n-1) = field n, e.g. (1UL << 22) = field 23 (row 5, module 3).
 * 0 = all fields work. */
#define GAME_DISABLED_FIELD_MASK        0UL
/* Card counts. Red and blue must each be even (pairs). Active fields that
 * get no card stay empty (dim white when revealed). Every rainbow field can
 * be used once per round.
 * All 25 fields working: 12 blue, 12 red, 0 purple, 1 rainbow.
 * Field 23 disabled:     10 blue, 12 red, 0 purple, 2 rainbow. */
#define GAME_BLUE_FIELD_COUNT           12U
#define GAME_RED_FIELD_COUNT            12U
#define GAME_PURPLE_FIELD_COUNT         0U
#define GAME_RAINBOW_FIELD_COUNT        1U
#define GAME_REVEAL_DURATION_MS         500U
#define GAME_FULL_REVEAL_DURATION_MS    1500U
/* A rainbow field is used (full reveal) when it detects both bands: at the
 * same time (purple), or red and blue one after the other with at most
 * GAME_RAINBOW_WINDOW_MS between them. 0 = only at the same time. */
#define GAME_RAINBOW_WINDOW_MS          5000U
/* Brightness, 0..255. About half of the NFC version (128/70/96/96), so
 * the board can run from USB power. */
#define GAME_COLOR_LEVEL                64U
#define GAME_PURPLE_BLUE_LEVEL          35U
#define GAME_RAINBOW_LEVEL              48U
#define GAME_START_GREEN_LEVEL          48U
#define GAME_EMPTY_WHITE_LEVEL          16U  /* empty field when revealed */
#define GAME_START_STEP_DELAY_MS        150U /* green start wave, per row */
#define GAME_START_DELAY_MS             1000U /* pause after power-on/reset before the wave */
#define GAME_VICTORY_FRAME_COUNT        24U
#define GAME_VICTORY_FRAME_DELAY_MS     35U
#define GAME_PURPLE_CHALLENGE_COUNT     2U
#define GAME_PURPLE_TARGET_COUNT        2U
#define GAME_PURPLE_DURATION_SECONDS    6U
#define GAME_PURPLE_DURATION_MS         (GAME_PURPLE_DURATION_SECONDS * 1000U)
#define GAME_PURPLE_BLINK_SLOW_MS       500U
#define GAME_PURPLE_BLINK_FAST_MS       70U
#define GAME_PURPLE_FIRST_MIN_SOLVED    4U
#define GAME_PURPLE_FIRST_MAX_SOLVED    6U
#define GAME_PURPLE_SECOND_MIN_SOLVED   16U
#define GAME_PURPLE_SECOND_MAX_SOLVED   18U
#define GAME_TIMER_SYNC_INTERVAL_MS     1000U
#define GAME_POLL_MS                    10U  /* how often the game reads the detection */
/* Logging in a pair (and the purple challenge) with two hands. The two
 * fields must have been TOUCHED at the same time: their touches overlap.
 * A touch is carrier on the input with gaps of up to GAME_TOUCH_HANG_MS
 * bridged, lasting at least GAME_TOUCH_MIN_MS (shorter runs are crosstalk).
 * Each field's colour may have been shown up to GAME_PAIR_WINDOW_MS ago, so
 * a field whose colour appears a little later, or drops out briefly, still
 * logs in. Touching one field after the other with one hand does not
 * overlap and does not log in. */
#define GAME_PAIR_WINDOW_MS             400U
#define GAME_TOUCH_HANG_MS              80U  /* > longest carrier gap of a touching band (60 ms) */
#define GAME_TOUCH_MIN_MS               100U
/* Mode button: push button from the GPIO to GND (internal pull-up), -1 = none.
 * After power-on the board runs the game (green start wave).
 *  - short press (< GAME_BUTTON_SHORT_MAX_MS) during the game: new game;
 *  - hold for GAME_BUTTON_LONG_MS: switch between the game and the colour
 *    display (yellow start wave): every field shows the band colour it
 *    detects, red, blue or purple. Hold again to go back to the game. */
#define GAME_BUTTON_GPIO                3
#define GAME_BUTTON_LONG_MS             5000U
#define GAME_BUTTON_SHORT_MAX_MS        1000U
#define GAME_BUTTON_DEBOUNCE_MS         30U
#define GAME_START_YELLOW_RED_LEVEL     48U  /* yellow start wave of the colour display */
#define GAME_START_YELLOW_GREEN_LEVEL   32U
