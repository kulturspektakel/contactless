#include "ev1.h"
#include <esp_log.h>
#include <stdbool.h>
#include <string.h>
#include "constants.h"
#include "http_auth_headers.h"
#include "pn532.h"
#include "rfid.h"

#define MUTABLE_IMAGE_OFFSET 12  // Pages 11–14; pages 8–10 never change in a payment.

_Static_assert(
    sizeof(((card_info_t*)0)->raw_payload) == CARD_IMAGE_LENGTH,
    "Raw card snapshot must cover pages 8 through 14"
);

static void calculate_password(uint8_t* uid, uint8_t* password, uint8_t* pack) {
  size_t len = LENGTH_ID + SALT_LENGTH;
  char data[len];
  uint8_t hash[20];
  memcpy(data, uid, LENGTH_ID);
  memcpy(&data[LENGTH_ID], SALT, SALT_LENGTH);
  create_sha1_hash(data, sizeof(data), hash);
  memcpy(password, &hash[16], 4);
  memcpy(pack, &hash[14], 2);
}

static bool authenticate_and_validate_pack(
    card_info_t* card,
    bool is_initilization,
    bool is_uninitialized
) {
  // authenticate
  uint8_t password[4] = {0xFF, 0xFF, 0xFF, 0xFF};
  uint8_t pack[2] = {0x00, 0x00};
  uint8_t pack_read[2] = {0x01, 0x01};  // initialize with different values than pack
  calculate_password(card->id, password, pack);

  if (!is_uninitialized && !ntag2xx_authenticate(password, pack_read)) {
    ESP_LOGE(RFID_TASK, "Authentication failed");
    // when initializing, we try even if authentication fails, because
    return false;
  }

  if (is_initilization) {
    ESP_LOGI(RFID_TASK, "Authentication successful");
    return true;
  }

  // validate PACK
  if (memcmp(pack, pack_read, 2) != 0) {
    ESP_LOGE(
        RFID_TASK,
        "PACK mismatch: %02x%02x != %02x%02x",
        pack[0],
        pack[1],
        pack_read[0],
        pack_read[1]
    );
    return false;
  }

  ESP_LOGI(RFID_TASK, "Authentication successful");
  return true;
}

static bool regular_payload_matches_pending(
    const uint8_t* observed,
    const uint8_t* intended,
    const card_info_t* baseline,
    uint16_t physical_counter
) {
  if (memcmp(observed, intended, CARD_IMAGE_LENGTH) == 0) {
    return true;
  }
  // Our increment occurs only after every payload page was written. A mixed
  // payload at the target counter is not an interruption of this sequence.
  if (physical_counter != baseline->data.regular.counter ||
      memcmp(observed, baseline->raw_payload, MUTABLE_IMAGE_OFFSET) != 0) {
    return false;
  }
  if (memcmp(observed, baseline->raw_payload, CARD_IMAGE_LENGTH) == 0) {
    return true;
  }
  // Even a page mixture must not overwrite a different, self-consistent signed
  // state. Verify using its stored counter, not the hardware counter.
  if (regular_payload_has_valid_signature(observed, baseline->id)) {
    return false;
  }
  for (size_t boundary = MUTABLE_IMAGE_OFFSET + 4; boundary < CARD_IMAGE_LENGTH;
       boundary += 4) {
    if (memcmp(
            observed + MUTABLE_IMAGE_OFFSET,
            intended + MUTABLE_IMAGE_OFFSET,
            boundary - MUTABLE_IMAGE_OFFSET
        ) == 0 &&
        memcmp(
            observed + boundary, baseline->raw_payload + boundary, CARD_IMAGE_LENGTH - boundary
        ) == 0) {
      return true;
    }
  }
  return false;
}

event_t ev1_read_card(byte_array_t* uid, card_info_t* card) {
  card_info_t new_card = {0};
  memcpy(new_card.id, uid->bytes, LENGTH_ID);

  // read /$$/ prefix and payload
  uint8_t data[CARD_IMAGE_LENGTH];
  if (!mfu_read_page(8, data, 16) || !mfu_read_page(12, data + 16, sizeof(data) - 16)) {
    ESP_LOGE(RFID_TASK, "Reading payload failed");
    return CARD_DETECTED_NOT_READABLE;
  }
  memcpy(new_card.raw_payload, data, sizeof(data));
  new_card.raw_payload_valid = true;

  // check if card is uninitialized
  char zeros[sizeof(data)] = {0};
  if (memcmp(data, zeros, sizeof(data)) == 0) {
    ESP_LOGI(RFID_TASK, "Card is empty");
    *card = new_card;
    return CARD_DETECTED_UNINITIALIZED;
  }

  // Regular cards count payments in hardware counter 0.
  uint16_t counter;
  bool regular = memcmp(data, "/$$/", 4) == 0;
  if (regular && !mfu_read_counter(0, &counter)) {
    return CARD_DETECTED_NOT_READABLE;
  }
  return parse_card(data, new_card, regular ? &counter : NULL, card);
}

bool ev1_write_card(card_info_t* card, const card_info_t* baseline) {
  if (card->type == REGULAR &&
      (baseline->type != REGULAR || !baseline->raw_payload_valid ||
       memcmp(card->id, baseline->id, LENGTH_ID) != 0 ||
       (uint32_t)card->data.regular.counter != (uint32_t)baseline->data.regular.counter + 1)) {
    ESP_LOGE(RFID_TASK, "Invalid pending transaction baseline or counter transition");
    return false;
  }

  // A card can disappear or change between immediate retries. Confirm identity
  // again before authentication, rather than relying on the cached read.
  byte_array_t uid = {0};
  if (!iso14443a_read_passive_target_id(
          PN532_MIFARE_ISO14443A, uid.bytes, &uid.length, I2C_READ_TIMEOUT
      ) ||
      uid.length != LENGTH_ID || memcmp(uid.bytes, card->id, LENGTH_ID) != 0) {
    ESP_LOGE(RFID_TASK, "Pending card could not be confirmed");
    return false;
  }
  if (!authenticate_and_validate_pack(card, false, false)) {
    return false;
  }

  uint16_t physical_counter = 0;
  uint8_t counter_diff = 0;
  if (card->type == REGULAR) {
    // Both initial attempts and retries require a successful fresh read. Only
    // this transaction's original counter or its intended result is explained.
    if (!mfu_read_counter(0, &physical_counter)) {
      ESP_LOGE(RFID_TASK, "Reading counter before write failed");
      return false;
    }
    if (physical_counter != baseline->data.regular.counter &&
        physical_counter != card->data.regular.counter) {
      ESP_LOGE(RFID_TASK, "Counter outside pending transaction: %u", physical_counter);
      return false;
    }
    counter_diff = card->data.regular.counter - physical_counter;
  }

  size_t base64_len = PAYLOAD_BASE64_LENGTH + 2;  // padding + terminator
  uint8_t write_data[base64_len];
  if (!regular_card_payload(card, write_data)) {
    ESP_LOGE(RFID_TASK, "Creating payload failed");
    return false;
  }

  bool payload_complete = false;
  if (card->type == REGULAR) {
    uint8_t observed[CARD_IMAGE_LENGTH];
    uint8_t intended[CARD_IMAGE_LENGTH];
    memcpy(intended, baseline->raw_payload, sizeof(intended));
    memcpy(
        intended + MUTABLE_IMAGE_OFFSET, write_data + 8, CARD_IMAGE_LENGTH - MUTABLE_IMAGE_OFFSET
    );
    if (!mfu_read_page(8, observed, 16) ||
        !mfu_read_page(12, observed + 16, sizeof(observed) - 16)) {
      ESP_LOGE(RFID_TASK, "Reading payload before write failed");
      return false;
    }
    if (!regular_payload_matches_pending(observed, intended, baseline, physical_counter)) {
      ESP_LOGE(RFID_TASK, "Card contents conflict with pending transaction; reconciliation required");
      return false;
    }
    payload_complete = memcmp(observed, intended, sizeof(observed)) == 0;
  }

  // Only pages 11–14 change. A fully written target needs at most its remaining
  // counter increment, never another payload rewrite.
  if (!payload_complete) {
    for (size_t i = 2; i < (PAYLOAD_BASE64_LENGTH + 1) / 4; i++) {
      if (!mfu_write_page(i + 9, &write_data[4 * i])) {
        ESP_LOGE(RFID_TASK, "Writing payload failed at block %d", i);
        return false;
      }
    }
  }

  if (card->type == REGULAR && counter_diff != 0) {
    ESP_LOGI(RFID_TASK, "Incrementing counter by %d", counter_diff);
    if (!mfu_increment_counter(0, counter_diff, physical_counter)) {
      ESP_LOGE(RFID_TASK, "Incrementing counter failed");
      return false;
    }
  }

  ESP_LOGI(RFID_TASK, "Write successful");
  return true;
}

bool ev1_initialize_card(card_info_t* card, bool is_uninitialized) {
  if (!authenticate_and_validate_pack(card, true, is_uninitialized)) {
    return false;
  }

  // set payload
  uint8_t writeData[6][4] = {
      // clang-format off
      {0xE1, 0x10, 0x06, 0x00}, // 03: OTP NDEF
      {0x03, 0x29, 0xD1, 0x01},
      {0x25, 0x55, 0x04, 'k' },
      {'u',  'l',  't',  '.' },
      {'c',  'a',  's',  'h' },
      {'/',  '$',  '$',  '/' },
      // clang-format on
  };
  if (card->type == CREW) {
    writeData[5][2] = 'c';
  }

  uint8_t password[4] = {0xFF, 0xFF, 0xFF, 0xFF};
  uint8_t pack[4] = {0x00, 0x00, 0x00, 0x00};
  calculate_password(card->id, password, pack);

  for (size_t i = 0; i < sizeof(writeData) / sizeof(writeData[0]); i++) {
    if (!mfu_write_page(i + 3, writeData[i])) {
      ESP_LOGE(RFID_TASK, "Writing payload failed at page %d", i);
      return false;
    }
  }

  uint8_t write_data[PAYLOAD_BASE64_LENGTH + 2];  // padding + terminator
  if (card->type == REGULAR) {
    regular_card_payload(card, write_data);
  } else if (card->type == CREW) {
    crew_card_payload(card, write_data);
  } else {
    ESP_LOGE(RFID_TASK, "Invalid card type");
    return false;
  }
  for (size_t i = 0; i < (PAYLOAD_BASE64_LENGTH + 1) / 4; i++) {
    if (!mfu_write_page(i + 9, &write_data[4 * i])) {
      ESP_LOGE(RFID_TASK, "Writing payload failed at page %d", i);
      return false;
    }
  }

  if (!is_uninitialized) {
    ESP_LOGI(RFID_TASK, "Card initialized successfully");
    return true;
  }

  uint8_t lastPage = 0x13;

  // set configuration
  uint8_t cfg0[] = {0x04 /* strong modulation */, 0x00, 0x00, 0x04 /* lock from page 4 */};
  if (!mfu_write_page(lastPage - 3, cfg0)) {
    ESP_LOGE(RFID_TASK, "Writing CFG0 failed");
    return false;
  }
  uint8_t cfg1[] = {0x07 /* AUTHLIM = 7 */, 0x05, 0x00, 0x00};
  if (!mfu_write_page(lastPage - 2, cfg1)) {
    ESP_LOGE(RFID_TASK, "Writing CFG1 failed");
    return false;
  }

  // set pack
  if (!mfu_write_page(lastPage, pack)) {
    ESP_LOGE(RFID_TASK, "Writing PACK failed");
    return false;
  }

  // set password last
  if (!mfu_write_page(lastPage - 1, password)) {
    ESP_LOGE(RFID_TASK, "Writing PWD failed");
    return false;
  }

  ESP_LOGI(RFID_TASK, "Card initialized successfully and config written");
  return true;
}
