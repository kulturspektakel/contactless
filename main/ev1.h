#pragma once

#include <stdbool.h>
#include "rfid.h"

// Mifare Ultralight EV1 cards: password-protected pages 4 onwards, the card
// image in pages 8–14 and the payment counter in hardware counter 0.

// Reads and parses the card image; sets current_card (see parse_card).
event_t ev1_read_card(byte_array_t* uid);
bool ev1_write_card(ultralight_card_info_t* card, const ultralight_card_info_t* baseline);
bool ev1_initialize_card(ultralight_card_info_t* card, bool is_uninitialized);
