#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "led_strip.h"

/* Extra bit in inputs[], set by main.c in game mode (never by the detector):
 * carrier seen on this input within the last GAME_INPUT_CARRIER_MS (two game
 * polls, so the game sees every burst). */
#define GAME_INPUT_CARRIER 0x04U
#define GAME_INPUT_CARRIER_MS (2U * GAME_POLL_MS)
/* More bits set by main.c in game mode: the band is present, i.e. the
 * detector holds that ID (confirmed within the display hold, also through a
 * saturation freeze), whatever single colour it displays. Pairs use these. */
#define GAME_INPUT_RED_HELD  0x08U
#define GAME_INPUT_BLUE_HELD 0x10U

/* Memory game; the logic follows the earlier NFC-chip version of the game.
 * Instead of NFC chips, the IBC detector provides one value per field
 * (DET_BLUE = blue band, DET_RED = red band, both = purple).
 * inputs[]: detector output per receiver, in field order (= IBC_RX_GPIO_LIST).
 * field_count must be a multiple of GAME_MODULES_PER_ROW (at most 32 fields,
 * at most 512 LEDs in total). Starts the game task and returns. */
esp_err_t game_start(led_strip_handle_t strip, const volatile uint8_t *inputs,
                     unsigned field_count, unsigned leds_per_field);
