#pragma once

#include <stdbool.h>
#include "rfid.h"

// Mifare Ultralight EV1 cards: password-protected pages 4 onwards, the card
// image in pages 8–14 and the payment counter in hardware counter 0.

// Reads and parses the card image into *card: set for a blank card or once
// the payload is decoded (see parse_card), else left unchanged.
event_t ev1_read_card(byte_array_t* uid, card_info_t* card);
// rfid.c has checked the transition (same card, counter + 1) and confirmed
// the card in this activation (the read, or reacquire_card() on a retry).
bool ev1_write_card(card_info_t* card, const card_info_t* baseline);
bool ev1_initialize_card(card_info_t* card, bool is_uninitialized);
