/* Memory game with IBC wristbands.
 *
 * The game logic follows the earlier NFC-chip version of this game (same
 * states, order, numbers and log/timer events). Differences:
 *  - Input: the IBC detector provides per field off / red / blue / purple
 *    (purple = both bands at once). Touching = putting down a chip, so
 *    touching reveals the field; a pair is logged in by touching both fields
 *    at once with both hands.
 *  - No white chip (every touch reveals) and no black chip: a new game is
 *    started with a short press on the mode button (GAME_BUTTON_GPIO) or
 *    with the reset button on the ESP.
 *  - Holding the mode button switches to a colour display (yellow start
 *    wave) where every field shows the detected band colour, and back.
 *  - Fields can be switched off (GAME_DISABLED_FIELD_MASK); active fields
 *    without a card stay empty and dark.
 *  - One LED strip with leds_per_field LEDs per field, in field order.
 *
 * Log lines "TIMER_EVENT:RESET|START|SYNC:<ms>|FINISH:<ms>" let an external
 * display show the game time.
 */
#include "game.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "detector.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ibc_config.h"

static const char *TAG = "game";

/* Logs name fields by position on the board: row R module M (1-based). */
#define FIELD_ROW(f) ((unsigned)((f) / GAME_MODULES_PER_ROW + 1U))
#define FIELD_MODULE(f) ((unsigned)((f) % GAME_MODULES_PER_ROW + 1U))

#define GAME_MAX_FIELDS 32U
#define GAME_MAX_LEDS 512U /* LED strip length limit */

typedef enum {
    GAME_INPUT_OFF = 0U,
    GAME_INPUT_RED,
    GAME_INPUT_BLUE,
    GAME_INPUT_PURPLE,
} game_input_t;

typedef enum {
    GAME_FIELD_BLUE = 0U,
    GAME_FIELD_RED,
    GAME_FIELD_PURPLE,
    GAME_FIELD_RAINBOW,
    GAME_FIELD_EMPTY,     /* active, but no card (fewer cards than fields) */
    GAME_FIELD_DISABLED,  /* no working receiver */
} game_field_color_t;

/* -------------------------------------------------------------------------- */
/* Hardware                                                                   */
/* -------------------------------------------------------------------------- */

static led_strip_handle_t s_strip;
static const volatile uint8_t *s_inputs;
static unsigned s_fields, s_rows, s_leds_per_field;
static uint8_t s_pixels[GAME_MAX_LEDS][3]; /* last sent RGB per LED */
static bool s_led_dirty;

static void led_set_pixel(size_t led, uint8_t red, uint8_t green, uint8_t blue)
{
    if (s_pixels[led][0] == red && s_pixels[led][1] == green && s_pixels[led][2] == blue)
        return;
    s_pixels[led][0] = red;
    s_pixels[led][1] = green;
    s_pixels[led][2] = blue;
    ESP_ERROR_CHECK(led_strip_set_pixel(s_strip, led, red, green, blue));
    s_led_dirty = true;
}

static void led_set_field_color(size_t field, uint8_t red, uint8_t green, uint8_t blue)
{
    for (size_t i = 0U; i < s_leds_per_field; ++i)
        led_set_pixel(field * s_leds_per_field + i, red, green, blue);
}

static void led_color_wheel(uint8_t position, uint8_t *red, uint8_t *green, uint8_t *blue)
{
    uint8_t raw_red = 0U, raw_green = 0U, raw_blue = 0U;

    if (position < 85U) {
        raw_red = (uint8_t)(255U - position * 3U);
        raw_green = (uint8_t)(position * 3U);
    } else if (position < 170U) {
        position = (uint8_t)(position - 85U);
        raw_green = (uint8_t)(255U - position * 3U);
        raw_blue = (uint8_t)(position * 3U);
    } else {
        position = (uint8_t)(position - 170U);
        raw_blue = (uint8_t)(255U - position * 3U);
        raw_red = (uint8_t)(position * 3U);
    }
    *red = (uint8_t)(((uint16_t)raw_red * GAME_RAINBOW_LEVEL) / 255U);
    *green = (uint8_t)(((uint16_t)raw_green * GAME_RAINBOW_LEVEL) / 255U);
    *blue = (uint8_t)(((uint16_t)raw_blue * GAME_RAINBOW_LEVEL) / 255U);
}

static void led_set_field_rainbow(size_t field, uint8_t phase)
{
    for (size_t i = 0U; i < s_leds_per_field; ++i) {
        uint8_t red, green, blue;
        const uint8_t position = (uint8_t)(phase + (uint8_t)(i * 256U / s_leds_per_field));
        led_color_wheel(position, &red, &green, &blue);
        led_set_pixel(field * s_leds_per_field + i, red, green, blue);
    }
}

static void led_transmit_if_changed(void)
{
    if (s_led_dirty) {
        ESP_ERROR_CHECK(led_strip_refresh(s_strip));
        s_led_dirty = false;
    }
}

static void game_read_inputs(game_input_t input[GAME_MAX_FIELDS])
{
    for (size_t field = 0U; field < s_fields; ++field) {
        const uint8_t m = s_inputs[field] & (DET_BLUE | DET_RED);
        input[field] = m == (DET_BLUE | DET_RED) ? GAME_INPUT_PURPLE :
                       m == DET_RED ? GAME_INPUT_RED :
                       m == DET_BLUE ? GAME_INPUT_BLUE : GAME_INPUT_OFF;
        if (GAME_DISABLED_FIELD_MASK & (1UL << field))
            input[field] = GAME_INPUT_OFF;
    }
}

/* -------------------------------------------------------------------------- */
/* Game state and rendering (as in the NFC version)                           */
/* -------------------------------------------------------------------------- */

static game_field_color_t game_hidden_color[GAME_MAX_FIELDS];
static bool game_field_solved[GAME_MAX_FIELDS];
static TickType_t game_reveal_until[GAME_MAX_FIELDS];
static TickType_t game_full_reveal_until = 0U;
static bool game_finished = false;
static bool game_timer_started = false;
static TickType_t game_timer_started_at = 0U;
static TickType_t game_timer_next_sync_at = 0U;
static uint8_t game_purple_trigger_solved[GAME_PURPLE_CHALLENGE_COUNT] = {0U};
static uint8_t game_next_purple_challenge = 0U;
static bool game_purple_challenge_active = false;
static uint8_t game_purple_targets[GAME_PURPLE_TARGET_COUNT] = {UINT8_MAX, UINT8_MAX};
static TickType_t game_purple_started_at = 0U;
static TickType_t game_purple_deadline = 0U;
static TickType_t game_purple_next_blink_at = 0U;
static bool game_purple_blink_on = false;

/* Two-hand login (GAME_PAIR_WINDOW_MS): when each field last showed the
 * colour of its card, and its latest touch: a carrier run (gaps up to
 * GAME_TOUCH_HANG_MS) of at least GAME_TOUCH_MIN_MS, from its first to its
 * last carrier. */
static TickType_t game_match_at[GAME_MAX_FIELDS];
static bool game_has_match[GAME_MAX_FIELDS];
/* Purple challenge and rainbow fields: when each field last showed the
 * RED / BLUE band (purple counts for both). */
static TickType_t game_red_at[GAME_MAX_FIELDS], game_blue_at[GAME_MAX_FIELDS];
static bool game_has_red[GAME_MAX_FIELDS], game_has_blue[GAME_MAX_FIELDS];
static TickType_t game_run_start[GAME_MAX_FIELDS], game_last_carrier[GAME_MAX_FIELDS];
static bool game_run_on[GAME_MAX_FIELDS];
static TickType_t game_touch_start[GAME_MAX_FIELDS], game_touch_end[GAME_MAX_FIELDS];
static bool game_touch_valid[GAME_MAX_FIELDS];

static bool game_deadline_active(TickType_t now, TickType_t deadline)
{
    return deadline != 0U && (int32_t)(deadline - now) > 0;
}

static bool game_is_normal(game_field_color_t color)
{
    return color == GAME_FIELD_BLUE || color == GAME_FIELD_RED || color == GAME_FIELD_PURPLE;
}

static void set_module_game_color(size_t field, game_field_color_t color)
{
    switch (color) {
        case GAME_FIELD_BLUE:
            led_set_field_color(field, 0U, 0U, GAME_COLOR_LEVEL);
            break;
        case GAME_FIELD_RED:
            led_set_field_color(field, GAME_COLOR_LEVEL, 0U, 0U);
            break;
        case GAME_FIELD_PURPLE:
            led_set_field_color(field, GAME_COLOR_LEVEL, 0U, GAME_PURPLE_BLUE_LEVEL);
            break;
        case GAME_FIELD_RAINBOW:
            led_set_field_rainbow(field, (uint8_t)(field * 29U));
            break;
        case GAME_FIELD_EMPTY:
            /* Not in the NFC version: without it, the empty field looked broken. */
            led_set_field_color(field, GAME_EMPTY_WHITE_LEVEL, GAME_EMPTY_WHITE_LEVEL,
                                GAME_EMPTY_WHITE_LEVEL);
            break;
        default:
            led_set_field_color(field, 0U, 0U, 0U);
            break;
    }
}

static void game_randomize_board(void)
{
    game_field_color_t deck[GAME_MAX_FIELDS];
    size_t active = 0U, index = 0U;

    for (size_t field = 0U; field < s_fields; ++field)
        if (!(GAME_DISABLED_FIELD_MASK & (1UL << field))) ++active;

    for (unsigned i = GAME_BLUE_FIELD_COUNT; i > 0U; --i) deck[index++] = GAME_FIELD_BLUE;
    for (unsigned i = GAME_RED_FIELD_COUNT; i > 0U; --i) deck[index++] = GAME_FIELD_RED;
    for (unsigned i = GAME_PURPLE_FIELD_COUNT; i > 0U; --i) deck[index++] = GAME_FIELD_PURPLE;
    for (unsigned i = GAME_RAINBOW_FIELD_COUNT; i > 0U; --i) deck[index++] = GAME_FIELD_RAINBOW;
    configASSERT(index <= active);
    while (index < active) deck[index++] = GAME_FIELD_EMPTY;

    for (size_t i = active - 1U; i > 0U; --i) {
        const size_t swap_index = (size_t)(esp_random() % (i + 1U));
        const game_field_color_t temporary = deck[i];
        deck[i] = deck[swap_index];
        deck[swap_index] = temporary;
    }

    index = 0U;
    for (size_t field = 0U; field < s_fields; ++field) {
        game_hidden_color[field] = (GAME_DISABLED_FIELD_MASK & (1UL << field)) ?
                                   GAME_FIELD_DISABLED : deck[index++];
        game_field_solved[field] = false;
        game_reveal_until[field] = 0U;
        game_has_match[field] = false; /* the cards changed */
        game_has_red[field] = false;
        game_has_blue[field] = false;
    }
}

static uint8_t game_random_range(uint8_t minimum, uint8_t maximum)
{
    configASSERT(maximum >= minimum);
    return (uint8_t)(minimum + esp_random() % (uint32_t)(maximum - minimum + 1U));
}

static void game_prepare_round(void)
{
    game_randomize_board();
    game_full_reveal_until = 0U;
    game_finished = false;
    game_next_purple_challenge = 0U;
    game_purple_challenge_active = false;
    game_purple_targets[0] = UINT8_MAX;
    game_purple_targets[1] = UINT8_MAX;
    game_purple_started_at = 0U;
    game_purple_deadline = 0U;
    game_purple_next_blink_at = 0U;
    game_purple_blink_on = false;

    game_purple_trigger_solved[0] = game_random_range(GAME_PURPLE_FIRST_MIN_SOLVED,
                                                      GAME_PURPLE_FIRST_MAX_SOLVED);
    game_purple_trigger_solved[1] = game_random_range(GAME_PURPLE_SECOND_MIN_SOLVED,
                                                      GAME_PURPLE_SECOND_MAX_SOLVED);

    ESP_LOGI(TAG, "Round layout: %u BLUE, %u RED, %u PURPLE, %u RAINBOW",
             (unsigned)GAME_BLUE_FIELD_COUNT, (unsigned)GAME_RED_FIELD_COUNT,
             (unsigned)GAME_PURPLE_FIELD_COUNT, (unsigned)GAME_RAINBOW_FIELD_COUNT);
    ESP_LOGI(TAG, "Purple challenges trigger at %u and %u solved fields",
             (unsigned)game_purple_trigger_solved[0], (unsigned)game_purple_trigger_solved[1]);
}

static void game_start_new(void)
{
    game_timer_started = false;
    game_timer_started_at = 0U;
    game_timer_next_sync_at = 0U;
    game_prepare_round();

    ESP_LOGI(TAG, "New game: timer waits for the first reveal");
    ESP_LOGI(TAG, "TIMER_EVENT:RESET");
}

static void game_restart_round_keep_timer(void)
{
    game_prepare_round();
    ESP_LOGW(TAG, "Purple challenge missed: round reshuffled, game timer continues");
}

/* Start wave: green = game, yellow = colour display. */
static void game_play_wave(uint8_t red_level, uint8_t green_level)
{
    /* One row at a time: a wave in strip direction, low peak current. */
    for (size_t active_row = 0U; active_row < s_rows; ++active_row) {
        for (size_t field = 0U; field < s_fields; ++field) {
            const bool lit = field / GAME_MODULES_PER_ROW == active_row;
            led_set_field_color(field, lit ? red_level : 0U, lit ? green_level : 0U, 0U);
        }
        led_transmit_if_changed();
        vTaskDelay(pdMS_TO_TICKS(GAME_START_STEP_DELAY_MS));
    }

    for (size_t field = 0U; field < s_fields; ++field) led_set_field_color(field, 0U, 0U, 0U);
    led_transmit_if_changed();
}

static void game_play_start_effect(void)
{
    ESP_LOGI(TAG, "Game ready - start signal");
    game_play_wave(0U, GAME_START_GREEN_LEVEL);
}

static size_t game_solved_normal_field_count(void)
{
    size_t solved_count = 0U;

    for (size_t field = 0U; field < s_fields; ++field)
        if (game_is_normal(game_hidden_color[field]) && game_field_solved[field]) ++solved_count;
    return solved_count;
}

static bool game_is_purple_target(size_t field)
{
    if (!game_purple_challenge_active) return false;
    for (size_t target = 0U; target < GAME_PURPLE_TARGET_COUNT; ++target)
        if (game_purple_targets[target] == field) return true;
    return false;
}

static bool game_choose_unsolved_color(game_field_color_t color, uint8_t excluded_field,
                                       uint8_t *selected_field)
{
    uint8_t candidates[GAME_MAX_FIELDS] = {0U};
    size_t candidate_count = 0U;

    for (size_t field = 0U; field < s_fields; ++field) {
        if (field != excluded_field && !game_field_solved[field] &&
            game_reveal_until[field] == 0U && game_hidden_color[field] == color)
            candidates[candidate_count++] = (uint8_t)field;
    }
    if (candidate_count == 0U) return false;
    *selected_field = candidates[esp_random() % candidate_count];
    return true;
}

static bool game_choose_any_unsolved_normal(uint8_t excluded_field, uint8_t *selected_field)
{
    uint8_t candidates[GAME_MAX_FIELDS] = {0U};
    size_t candidate_count = 0U;

    for (size_t field = 0U; field < s_fields; ++field) {
        if (field != excluded_field && !game_field_solved[field] &&
            game_reveal_until[field] == 0U && game_is_normal(game_hidden_color[field]))
            candidates[candidate_count++] = (uint8_t)field;
    }
    if (candidate_count == 0U) return false;
    *selected_field = candidates[esp_random() % candidate_count];
    return true;
}

static bool game_start_purple_challenge(TickType_t now)
{
    uint8_t first = UINT8_MAX;
    uint8_t second = UINT8_MAX;
    const bool red_found = game_choose_unsolved_color(GAME_FIELD_RED, UINT8_MAX, &first);
    const bool blue_found = game_choose_unsolved_color(GAME_FIELD_BLUE, first, &second);

    if (!red_found || !blue_found) {
        ESP_LOGW(TAG, "Could not select one RED and one BLUE; using remaining fields");
        if (!red_found && !game_choose_any_unsolved_normal(second, &first)) return false;
        if (!blue_found && !game_choose_any_unsolved_normal(first, &second)) return false;
    }
    if (first == UINT8_MAX || second == UINT8_MAX || first == second) return false;

    game_purple_targets[0] = first;
    game_purple_targets[1] = second;
    for (size_t target = 0U; target < GAME_PURPLE_TARGET_COUNT; ++target) {
        const uint8_t field = game_purple_targets[target];
        game_hidden_color[field] = GAME_FIELD_PURPLE;
        game_reveal_until[field] = 0U;
        game_has_match[field] = false;
        game_has_red[field] = game_has_blue[field] = false; /* only touches from now on */
    }

    game_purple_challenge_active = true;
    game_purple_started_at = now;
    game_purple_deadline = now + pdMS_TO_TICKS(GAME_PURPLE_DURATION_MS);
    game_purple_next_blink_at = now + pdMS_TO_TICKS(GAME_PURPLE_BLINK_SLOW_MS);
    game_purple_blink_on = true;

    ESP_LOGI(TAG, "Purple challenge %u/%u: row %u module %u and row %u module %u, %u ms",
             (unsigned)(game_next_purple_challenge + 1U), (unsigned)GAME_PURPLE_CHALLENGE_COUNT,
             FIELD_ROW(first), FIELD_MODULE(first), FIELD_ROW(second), FIELD_MODULE(second),
             (unsigned)GAME_PURPLE_DURATION_MS);
    return true;
}

static bool game_maybe_start_purple_challenge(TickType_t now)
{
    if (game_purple_challenge_active ||
        game_next_purple_challenge >= GAME_PURPLE_CHALLENGE_COUNT) return false;
    if (game_solved_normal_field_count() < game_purple_trigger_solved[game_next_purple_challenge])
        return false;
    return game_start_purple_challenge(now);
}

static uint32_t game_purple_blink_interval_ms(TickType_t now)
{
    const TickType_t duration_ticks = pdMS_TO_TICKS(GAME_PURPLE_DURATION_MS);
    TickType_t elapsed_ticks = now - game_purple_started_at;

    if (elapsed_ticks > duration_ticks) elapsed_ticks = duration_ticks;
    const uint32_t interval_range = GAME_PURPLE_BLINK_SLOW_MS - GAME_PURPLE_BLINK_FAST_MS;
    const uint32_t reduction =
        (uint32_t)(((uint64_t)interval_range * elapsed_ticks) / duration_ticks);
    return GAME_PURPLE_BLINK_SLOW_MS - reduction;
}

static void game_update_purple_blink(TickType_t now)
{
    if (!game_purple_challenge_active || game_purple_next_blink_at == 0U ||
        game_deadline_active(now, game_purple_next_blink_at)) return;
    game_purple_blink_on = !game_purple_blink_on;
    game_purple_next_blink_at = now + pdMS_TO_TICKS(game_purple_blink_interval_ms(now));
}

static bool game_purple_challenge_timed_out(TickType_t now)
{
    return game_purple_challenge_active && !game_deadline_active(now, game_purple_deadline);
}

/* Two-hand login helpers (GAME_PAIR_WINDOW_MS). */
static bool game_input_matches_field(game_field_color_t hidden, game_input_t input);

static void game_track_touches(const game_input_t input[GAME_MAX_FIELDS], TickType_t now)
{
    for (size_t field = 0U; field < s_fields; ++field) {
        /* Pairs: the card's band is present (held by the detector), not
         * only displayed. With both players close together the other
         * band couples in and the displayed single colour flips between
         * red, blue and purple; recording all25_10ms_red2 (red band, blue
         * player standing next to the board): RED displayed 74 % of the
         * touch time, RED held 98 %. */
        const uint8_t bits = s_inputs[field];
        const game_field_color_t hidden = game_hidden_color[field];
        const bool match = hidden == GAME_FIELD_RED ? (bits & GAME_INPUT_RED_HELD) != 0U :
                           hidden == GAME_FIELD_BLUE ? (bits & GAME_INPUT_BLUE_HELD) != 0U :
                           game_input_matches_field(hidden, input[field]);
        if (match && !(GAME_DISABLED_FIELD_MASK & (1UL << field))) {
            game_match_at[field] = now;
            game_has_match[field] = true;
        }
        if (input[field] == GAME_INPUT_RED || input[field] == GAME_INPUT_PURPLE) {
            game_red_at[field] = now;
            game_has_red[field] = true;
        }
        if (input[field] == GAME_INPUT_BLUE || input[field] == GAME_INPUT_PURPLE) {
            game_blue_at[field] = now;
            game_has_blue[field] = true;
        }
        if (!(s_inputs[field] & GAME_INPUT_CARRIER)) continue;
        /* A band leaves at most ~60 ms without carrier; a longer gap starts
         * a new run. */
        if (!game_run_on[field] ||
            now - game_last_carrier[field] > pdMS_TO_TICKS(GAME_TOUCH_HANG_MS)) {
            game_run_on[field] = true;
            game_run_start[field] = now;
        }
        game_last_carrier[field] = now;
        if (now - game_run_start[field] >= pdMS_TO_TICKS(GAME_TOUCH_MIN_MS)) {
            game_touch_start[field] = game_run_start[field];
            game_touch_end[field] = now;
            game_touch_valid[field] = true;
        }
    }
}

static bool game_recent_match(size_t field, TickType_t now)
{
    return game_has_match[field] &&
           now - game_match_at[field] <= pdMS_TO_TICKS(GAME_PAIR_WINDOW_MS);
}

static bool game_touches_overlap(size_t a, size_t b)
{
    if (!game_touch_valid[a] || !game_touch_valid[b]) return false;
    const TickType_t start = (int32_t)(game_touch_start[a] - game_touch_start[b]) > 0 ?
                             game_touch_start[a] : game_touch_start[b];
    const TickType_t end = (int32_t)(game_touch_end[a] - game_touch_end[b]) < 0 ?
                           game_touch_end[a] : game_touch_end[b];
    return (int32_t)(end - start) >= 0;
}

static bool game_recent_band(bool have, TickType_t at, TickType_t now)
{
    return have && now - at <= pdMS_TO_TICKS(GAME_PAIR_WINDOW_MS);
}

/* Rainbow field: both bands at once (purple), or red and blue one after the
 * other, each seen within the last GAME_RAINBOW_WINDOW_MS. Called after
 * game_track_touches(), so this poll's colour counts. */
static bool game_rainbow_both_bands(size_t field, game_input_t input, TickType_t now)
{
    if (input == GAME_INPUT_PURPLE) return true;
    const TickType_t window = pdMS_TO_TICKS(GAME_RAINBOW_WINDOW_MS);
    return game_has_red[field] && game_has_blue[field] &&
           now - game_red_at[field] <= window && now - game_blue_at[field] <= window;
}

/* Both purple fields are solved together when, with overlapping touches,
 * one field shows RED and the other BLUE (either way round; a field with
 * both bands counts as either): one player per field, or both players on
 * both fields. Colours count for GAME_PAIR_WINDOW_MS, as for pairs. */
_Static_assert(GAME_PURPLE_TARGET_COUNT == 2U, "purple challenge rule assumes two fields");
static bool game_try_complete_purple_challenge(TickType_t now)
{
    if (!game_purple_challenge_active) return false;

    const uint8_t a = game_purple_targets[0], b = game_purple_targets[1];
    const bool red_a = game_recent_band(game_has_red[a], game_red_at[a], now);
    const bool blue_a = game_recent_band(game_has_blue[a], game_blue_at[a], now);
    const bool red_b = game_recent_band(game_has_red[b], game_red_at[b], now);
    const bool blue_b = game_recent_band(game_has_blue[b], game_blue_at[b], now);
    if (!((red_a && blue_b) || (blue_a && red_b))) return false;
    if (!game_touches_overlap(a, b)) return false;

    for (size_t target = 0U; target < GAME_PURPLE_TARGET_COUNT; ++target) {
        const uint8_t field = game_purple_targets[target];
        game_field_solved[field] = true;
        game_reveal_until[field] = 0U;
    }

    ESP_LOGI(TAG, "Purple challenge %u/%u solved in time",
             (unsigned)(game_next_purple_challenge + 1U), (unsigned)GAME_PURPLE_CHALLENGE_COUNT);

    ++game_next_purple_challenge;
    game_purple_challenge_active = false;
    game_purple_started_at = 0U;
    game_purple_deadline = 0U;
    game_purple_next_blink_at = 0U;
    game_purple_blink_on = false;
    return true;
}

static void game_start_timer(TickType_t now)
{
    if (!game_timer_started) {
        game_timer_started = true;
        game_timer_started_at = now;
        game_timer_next_sync_at = now + pdMS_TO_TICKS(GAME_TIMER_SYNC_INTERVAL_MS);
        ESP_LOGI(TAG, "Game timer started by first reveal");
        ESP_LOGI(TAG, "TIMER_EVENT:START");
    }
}

static uint64_t game_elapsed_ms(TickType_t now)
{
    return ((uint64_t)(now - game_timer_started_at) * 1000ULL) / configTICK_RATE_HZ;
}

static void game_emit_timer_sync(TickType_t now)
{
    if (!game_timer_started || game_finished || game_timer_next_sync_at == 0U ||
        game_deadline_active(now, game_timer_next_sync_at)) return;
    ESP_LOGI(TAG, "TIMER_EVENT:SYNC:%llu", (unsigned long long)game_elapsed_ms(now));
    game_timer_next_sync_at = now + pdMS_TO_TICKS(GAME_TIMER_SYNC_INTERVAL_MS);
}

static void game_log_completion_time(TickType_t now)
{
    if (!game_timer_started) {
        ESP_LOGI(TAG, "Game completed before the timer was started");
        return;
    }
    const uint64_t elapsed_ms = game_elapsed_ms(now);
    ESP_LOGI(TAG, "Game time: %llu:%02llu,%03llu",
             (unsigned long long)(elapsed_ms / 60000ULL),
             (unsigned long long)((elapsed_ms / 1000ULL) % 60ULL),
             (unsigned long long)(elapsed_ms % 1000ULL));
    ESP_LOGI(TAG, "TIMER_EVENT:FINISH:%llu", (unsigned long long)elapsed_ms);
}

static void game_render_board(const game_input_t input[GAME_MAX_FIELDS], TickType_t now)
{
    (void)input; /* touching alone never lights a field (as in the NFC version) */
    const bool full_reveal_active = game_deadline_active(now, game_full_reveal_until);

    for (size_t field = 0U; field < s_fields; ++field) {
        const game_field_color_t hidden = game_hidden_color[field];
        const bool single_reveal_active = game_deadline_active(now, game_reveal_until[field]);

        if (game_is_purple_target(field)) {
            if (game_purple_blink_on) set_module_game_color(field, GAME_FIELD_PURPLE);
            else led_set_field_color(field, 0U, 0U, 0U);
        } else if (game_field_solved[field] || full_reveal_active || single_reveal_active) {
            set_module_game_color(field, hidden);
        } else {
            /* Hidden fields and colored login attempts stay dark. */
            led_set_field_color(field, 0U, 0U, 0U);
        }
    }
    led_transmit_if_changed();
}

static bool game_input_matches_field(game_field_color_t hidden, game_input_t input)
{
    if (hidden == GAME_FIELD_BLUE) return input == GAME_INPUT_BLUE;
    if (hidden == GAME_FIELD_RED) return input == GAME_INPUT_RED;
    if (hidden == GAME_FIELD_PURPLE) return input == GAME_INPUT_PURPLE;
    return false;
}

/* A pair = two unsolved fields with the same card colour whose touches
 * overlapped and which both showed that colour within GAME_PAIR_WINDOW_MS
 * (the NFC version: both chips on the reader at the same moment). */
static bool game_solve_valid_pairs(TickType_t now)
{
    bool solved_any_pair = false;
    static const game_field_color_t pair_colors[] = {GAME_FIELD_BLUE, GAME_FIELD_RED};

    for (size_t color_index = 0U; color_index < 2U; ++color_index) {
        uint8_t candidates[GAME_MAX_FIELDS] = {0U};
        size_t candidate_count = 0U;
        const game_field_color_t pair_color = pair_colors[color_index];

        for (size_t field = 0U; field < s_fields; ++field) {
            if (!game_field_solved[field] && game_hidden_color[field] == pair_color &&
                game_recent_match(field, now))
                candidates[candidate_count++] = (uint8_t)field;
        }

        for (size_t i = 0U; i < candidate_count; ++i) {
            const uint8_t first = candidates[i];
            if (game_field_solved[first]) continue;
            uint8_t second = UINT8_MAX;
            for (size_t j = i + 1U; j < candidate_count && second == UINT8_MAX; ++j)
                if (!game_field_solved[candidates[j]] && game_touches_overlap(first, candidates[j]))
                    second = candidates[j];
            if (second == UINT8_MAX) continue;
            game_field_solved[first] = true;
            game_field_solved[second] = true;
            game_reveal_until[first] = 0U;
            game_reveal_until[second] = 0U;
            solved_any_pair = true;
            ESP_LOGI(TAG, "Pair solved: row %u module %u and row %u module %u",
                     FIELD_ROW(first), FIELD_MODULE(first), FIELD_ROW(second), FIELD_MODULE(second));
        }
    }
    return solved_any_pair;
}

static bool game_all_normal_fields_solved(void)
{
    for (size_t field = 0U; field < s_fields; ++field)
        if (game_is_normal(game_hidden_color[field]) && !game_field_solved[field]) return false;
    return true;
}

static void game_play_victory_effect(void)
{
    ESP_LOGI(TAG, "All %u normal fields solved - victory rainbow",
             (unsigned)game_solved_normal_field_count());

    for (uint8_t frame = 0U; frame < GAME_VICTORY_FRAME_COUNT; ++frame) {
        for (size_t field = 0U; field < s_fields; ++field) {
            const size_t row = field / GAME_MODULES_PER_ROW, module = field % GAME_MODULES_PER_ROW;
            led_set_field_rainbow(field, (uint8_t)(frame * 17U + row * 31U + module * 23U));
        }
        led_transmit_if_changed();
        vTaskDelay(pdMS_TO_TICKS(GAME_VICTORY_FRAME_DELAY_MS));
    }
}

/* -------------------------------------------------------------------------- */
/* Mode button and colour display                                             */
/* -------------------------------------------------------------------------- */

typedef enum { BUTTON_NONE, BUTTON_SHORT, BUTTON_LONG } button_event_t;

/* Called every poll. BUTTON_LONG fires once while the button is still held
 * (after GAME_BUTTON_LONG_MS); BUTTON_SHORT on release of a short press. */
static button_event_t game_poll_button(TickType_t now)
{
#if GAME_BUTTON_GPIO >= 0
    static bool raw_last = false, pressed = false, long_done = false;
    static TickType_t raw_since = 0U, pressed_at = 0U;
    const bool raw = gpio_get_level(GAME_BUTTON_GPIO) == 0;

    if (raw != raw_last) {
        raw_last = raw;
        raw_since = now;
    }
    if (raw != pressed && now - raw_since >= pdMS_TO_TICKS(GAME_BUTTON_DEBOUNCE_MS)) {
        pressed = raw;
        if (pressed) {
            pressed_at = now;
            long_done = false;
        } else if (!long_done && now - pressed_at < pdMS_TO_TICKS(GAME_BUTTON_SHORT_MAX_MS)) {
            return BUTTON_SHORT;
        }
    }
    if (pressed && !long_done && now - pressed_at >= pdMS_TO_TICKS(GAME_BUTTON_LONG_MS)) {
        long_done = true;
        return BUTTON_LONG;
    }
#else
    (void)now;
#endif
    return BUTTON_NONE;
}

/* Colour display: every field shows what its detector sees. */
static void game_render_display(const game_input_t input[GAME_MAX_FIELDS])
{
    for (size_t field = 0U; field < s_fields; ++field) {
        switch (input[field]) {
        case GAME_INPUT_BLUE: set_module_game_color(field, GAME_FIELD_BLUE); break;
        case GAME_INPUT_RED: set_module_game_color(field, GAME_FIELD_RED); break;
        case GAME_INPUT_PURPLE: set_module_game_color(field, GAME_FIELD_PURPLE); break;
        default: led_set_field_color(field, 0U, 0U, 0U); break;
        }
    }
    led_transmit_if_changed();
}

static void game_task(void *argument)
{
    (void)argument;
    game_input_t previous_input[GAME_MAX_FIELDS] = {GAME_INPUT_OFF};
    game_input_t current_input[GAME_MAX_FIELDS] = {GAME_INPUT_OFF};
    bool display_mode = false;

    game_start_new();
    /* Unlike the NFC version (wave only after all NFC readers are
     * initialised), the receiver is ready ~0.4 s after reset: wait so the
     * wave is noticed. */
    vTaskDelay(pdMS_TO_TICKS(GAME_START_DELAY_MS));
    game_play_start_effect();
    game_read_inputs(current_input);
    game_render_board(current_input, xTaskGetTickCount());

    while (true) {
        /* The NFC version woke on NFC changes or expiring timers; here the
         * detector output is read every GAME_POLL_MS. */
        vTaskDelay(pdMS_TO_TICKS(GAME_POLL_MS));
        TickType_t now = xTaskGetTickCount();
        game_read_inputs(current_input);

        const button_event_t button = game_poll_button(now);
        if (button == BUTTON_LONG || (button == BUTTON_SHORT && !display_mode)) {
            if (button == BUTTON_LONG) display_mode = !display_mode;
            if (display_mode) {
                ESP_LOGI(TAG, "Mode button: colour display");
                ESP_LOGI(TAG, "TIMER_EVENT:RESET");
                game_play_wave(GAME_START_YELLOW_RED_LEVEL, GAME_START_YELLOW_GREEN_LEVEL);
            } else {
                ESP_LOGI(TAG, "Mode button: %s", button == BUTTON_LONG ? "game" : "new game");
                game_start_new();
                game_play_start_effect();
                game_render_board(current_input, xTaskGetTickCount());
            }
            game_read_inputs(current_input);
            memcpy(previous_input, current_input, sizeof(previous_input));
            continue;
        }
        if (display_mode) {
            game_render_display(current_input);
            memcpy(previous_input, current_input, sizeof(previous_input));
            continue;
        }

        if (!game_deadline_active(now, game_full_reveal_until)) game_full_reveal_until = 0U;
        for (size_t field = 0U; field < s_fields; ++field)
            if (!game_deadline_active(now, game_reveal_until[field])) game_reveal_until[field] = 0U;

        game_update_purple_blink(now);
        game_emit_timer_sync(now);

        if (!game_finished && game_purple_challenge_timed_out(now)) {
            game_restart_round_keep_timer();
            game_play_start_effect();
            now = xTaskGetTickCount();
            game_render_board(current_input, now);
            memcpy(previous_input, current_input, sizeof(previous_input));
            continue;
        }

        if (!game_finished) {
            for (size_t field = 0U; field < s_fields; ++field) {
                /* Touch = chip just placed: new or changed band colour. */
                const bool reveal_touch_started =
                    current_input[field] != GAME_INPUT_OFF &&
                    current_input[field] != previous_input[field];

                /* A used rainbow field is solved, so it is excluded here too. */
                if (reveal_touch_started && !game_field_solved[field] &&
                    game_hidden_color[field] != GAME_FIELD_DISABLED) {
                    game_start_timer(now);
                    game_reveal_until[field] = now + pdMS_TO_TICKS(GAME_REVEAL_DURATION_MS);
                    ESP_LOGI(TAG, "REVEAL touch on row %u module %u", FIELD_ROW(field), FIELD_MODULE(field));
                }
            }

            game_track_touches(current_input, now);

            /* The NFC version has one rainbow field and one "used" flag per
             * round. Here every rainbow field can be used once per round
             * (marked as solved; with one rainbow field this is identical),
             * so a second rainbow field (GAME_RAINBOW_FIELD_COUNT 2) stays
             * playable. */
            for (size_t field = 0U; field < s_fields; ++field) {
                if (game_hidden_color[field] == GAME_FIELD_RAINBOW &&
                    !game_field_solved[field] &&
                    game_rainbow_both_bands(field, current_input[field], now)) {
                    game_field_solved[field] = true;
                    game_reveal_until[field] = 0U;
                    game_full_reveal_until = now + pdMS_TO_TICKS(GAME_FULL_REVEAL_DURATION_MS);
                    ESP_LOGI(TAG, "RAINBOW row %u module %u (%s): full reveal for %u ms",
                             FIELD_ROW(field), FIELD_MODULE(field),
                             current_input[field] == GAME_INPUT_PURPLE ? "both bands at once" :
                                                                         "red and blue one after the other",
                             (unsigned)GAME_FULL_REVEAL_DURATION_MS);
                }
            }

            (void)game_try_complete_purple_challenge(now);
            (void)game_solve_valid_pairs(now);
            (void)game_maybe_start_purple_challenge(now);

            if (game_all_normal_fields_solved()) {
                game_log_completion_time(now);
                game_finished = true;
                game_play_victory_effect();
            } else {
                game_render_board(current_input, now);
            }
        }

        memcpy(previous_input, current_input, sizeof(previous_input));
    }
}

esp_err_t game_start(led_strip_handle_t strip, const volatile uint8_t *inputs,
                     unsigned field_count, unsigned leds_per_field)
{
    if (strip == NULL || inputs == NULL || field_count == 0U || field_count > GAME_MAX_FIELDS ||
        field_count % GAME_MODULES_PER_ROW != 0U || leds_per_field == 0U ||
        field_count * leds_per_field > sizeof(s_pixels) / sizeof(s_pixels[0]))
        return ESP_ERR_INVALID_ARG;
#if GAME_BUTTON_GPIO >= 0
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << GAME_BUTTON_GPIO, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const esp_err_t button_err = gpio_config(&button);
    if (button_err != ESP_OK) return button_err;
#endif
    s_strip = strip;
    s_inputs = inputs;
    s_fields = field_count;
    s_rows = field_count / GAME_MODULES_PER_ROW;
    s_leds_per_field = leds_per_field;
    memset(s_pixels, 0xFF, sizeof(s_pixels)); /* force the first write */
    return xTaskCreate(game_task, "game", 6144, NULL, 6, NULL) == pdPASS ? ESP_OK : ESP_FAIL;
}
