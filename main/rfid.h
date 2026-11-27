#pragma once

#include <stdbool.h>
#include <stdint.h>

#define LENGTH_ID 7
#define LENGTH_COUNTER 2
#define LENGTH_DEPOSIT 1
#define LENGTH_BALANCE 2
#define LENGTH_SIGNATURE 5
#define LENGTH_VALID_UNTIL 2

#define PAYLOAD_BASE64_LENGTH 23
#define CARD_IMAGE_LENGTH (4 + PAYLOAD_BASE64_LENGTH + 1)

#include "state_machine.h"

typedef struct {
  uint8_t bytes[10];
  uint8_t length;
} byte_array_t;

void rfid(void* params);
// The card last read. Only the RFID task writes it; chip drivers fill the
// card_info_t they are passed instead.
extern card_info_t current_card;

// Card format, shared by the chip drivers (ev1.c). A card image is the
// "/$$/" or "/$c/" prefix followed by the web-safe Base64 payload.

// Decodes and verifies a card image. new_card carries what the chip driver
// knows (UID, chip, raw image); the result goes to *card once the payload is
// decoded, even if verification fails, and *card is left unchanged before
// that. A regular card's counter is hardware_counter if the chip has one (it
// must match the payload's), else the payload's.
event_t parse_card(
    uint8_t data[CARD_IMAGE_LENGTH],
    card_info_t new_card,
    const uint16_t* hardware_counter,
    card_info_t* card
);
// write_data receives PAYLOAD_BASE64_LENGTH characters, 0xFE and a terminator.
bool regular_card_payload(card_info_t* card, uint8_t* write_data);
bool crew_card_payload(card_info_t* card, uint8_t* write_data);
bool regular_payload_has_valid_signature(const uint8_t* raw, const uint8_t* uid);
