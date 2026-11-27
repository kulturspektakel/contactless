#pragma once

#include <stdbool.h>
#include "rfid.h"

// NTAG 424 DNA cards (regular cards only). The NDEF file holds the same URL
// and card image as an EV1 card, readable by anyone. Writes need AES keys
// derived per card from one master key: Key 0 for init, Key 1 for the card
// image. Section numbers refer to the NT4H2421Gx datasheet, Rev. 3.0.

// Loads the master key from NVS (device_config/ntag_key, 16-byte blob).
// Without it, NTAG 424 cards read as invalid.
void ntag424_load_key(void);

// For an ISO-DEP target that isn't an NTAG 424 DNA (e.g. a phone), returns
// CARD_DETECTED_NOT_READABLE. Otherwise like ev1_read_card.
event_t ntag424_read_card(byte_array_t* uid, card_info_t* card);
bool ntag424_initialize_card(card_info_t* card, bool is_uninitialized);
