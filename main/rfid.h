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
extern ultralight_card_info_t current_card;

// Card format, shared by the chip drivers (ev1.c). A card image is the
// "/$$/" or "/$c/" prefix followed by the web-safe Base64 payload.

// Decodes and verifies a card image. Sets current_card once the payload is
// decoded, even if verification fails.
event_t parse_card(uint8_t data[CARD_IMAGE_LENGTH], ultralight_card_info_t new_card);
// write_data receives PAYLOAD_BASE64_LENGTH characters, 0xFE and a terminator.
bool regular_card_payload(ultralight_card_info_t* card, uint8_t* write_data);
bool crew_card_payload(ultralight_card_info_t* card, uint8_t* write_data);
bool regular_payload_has_valid_signature(const uint8_t* raw, const uint8_t* uid);
