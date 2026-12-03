#pragma once

#include <stdbool.h>
#include "rfid.h"

// NTAG 424 DNA cards (regular cards only). The NDEF file holds an EV1 card's
// payload under "https://kult.cash/$/", readable by anyone. Writes need AES keys
// derived per card from one master key: Key 0 for init, Key 1 for the card
// image. Section numbers refer to the NT4H2421Gx datasheet, Rev. 3.0.

// Loads the master key from NVS (device_config/ntag_key, 16-byte blob).
// Without it, NTAG 424 cards read as invalid.
void ntag424_load_key(void);

// True if the inlisted target's ATS is an NTAG 424 DNA's, so it isn't a phone.
bool ntag424_recognized(void);

// One authenticated Key 1 session per PN532 activation: a read opens it, and
// a write in the same activation reuses it. A read with the session still
// open (the verify read after a write) returns the image it last read or
// wrote, without an exchange.

// For an ISO-DEP target that isn't an NTAG 424 DNA (e.g. a phone), returns
// CARD_DETECTED_NOT_READABLE. Otherwise like ev1_read_card.
event_t ntag424_read_card(byte_array_t* uid, card_info_t* card);
// Writes the target image if the card still holds baseline's image; succeeds
// without writing if it already holds the target. rfid.c has checked the
// transition (same card, counter + 1).
bool ntag424_write_card(card_info_t* card, const card_info_t* baseline);
bool ntag424_initialize_card(card_info_t* card, bool is_uninitialized);
