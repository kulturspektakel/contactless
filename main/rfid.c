#include "rfid.h"
#include <esp_log.h>
#include <mbedtls/base64.h>
#include <stdbool.h>
#include <string.h>
#include "constant_time_internal.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http_auth_headers.h"
#include "local_config.h"
#include "mbedtls/sha1.h"
#include "pn532.h"
#include "event_group.h"
#include "state_machine.h"
#include "vas.h"

typedef struct {
  uint8_t bytes[10];
  uint8_t length;
} byte_array_t;

static uint8_t NDEF_KEY_A[6] = {0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7};
static uint8_t PAGE_4[16] = {
    0x00,
    0x00,
    0x03,
    0x2B,
    0xD1,
    0x01,
    0x27,
    0x55,
    0x04,
    0x6B,
    0x75,
    0x6C,
    0x74,
    0x2E,
    0x63,
    0x61
};
ultralight_card_info_t current_card = {0};

#define MINIMUM_CARD_TIME 1500
#define RFID_POLL_INTERVAL 100  // ms between polls while no card is present
#define RFID_POLL_TIMEOUT 500   // ms; one activation attempt answers well within this
#define VAS_COOLDOWN 3000       // ms with the field off after an Apple VAS read
#define OFFSET_COUNTER LENGTH_ID
#define OFFSET_VALID_UNTIL LENGTH_ID
#define OFFSET_DEPOSIT LENGTH_ID + LENGTH_COUNTER
#define OFFSET_BALANCE LENGTH_ID + LENGTH_COUNTER + LENGTH_DEPOSIT
#define OFFSET_SIGNATURE LENGTH_ID + LENGTH_COUNTER + LENGTH_DEPOSIT + LENGTH_BALANCE

#define PAYLOAD_RAW_LENGTH \
  LENGTH_ID + LENGTH_COUNTER + LENGTH_DEPOSIT + LENGTH_BALANCE + LENGTH_SIGNATURE
#define PAYLOAD_BASE64_LENGTH 23
#define CARD_IMAGE_LENGTH (4 + PAYLOAD_BASE64_LENGTH + 1)
#define MUTABLE_IMAGE_OFFSET 12  // Pages 11–14; pages 8–10 never change in a payment.

_Static_assert(
    sizeof(((ultralight_card_info_t*)0)->raw_payload) == CARD_IMAGE_LENGTH,
    "Raw card snapshot must cover pages 8 through 14"
);

#define SIGNATURE_INPUT_LENGTH \
  LENGTH_ID + LENGTH_COUNTER + LENGTH_DEPOSIT + LENGTH_BALANCE + SALT_LENGTH

static void calculate_signature_ultralight(
    uint8_t target[LENGTH_SIGNATURE],
    ultralight_card_info_t* card
) {
  char hash_input[SIGNATURE_INPUT_LENGTH] = {0};
  memcpy(hash_input, &card->id, LENGTH_ID);
  if (card->type == REGULAR) {
    memcpy(hash_input + OFFSET_COUNTER, &card->data.regular.counter, LENGTH_COUNTER);
    memcpy(hash_input + OFFSET_DEPOSIT, &card->data.regular.deposit, LENGTH_DEPOSIT);
    memcpy(hash_input + OFFSET_BALANCE, &card->data.regular.balance, LENGTH_BALANCE);
  } else {
    memcpy(hash_input + OFFSET_VALID_UNTIL, &card->data.crew.valid_until, LENGTH_VALID_UNTIL);
  }
  memcpy(hash_input + OFFSET_SIGNATURE, SALT, SALT_LENGTH);
  uint8_t hash[20];
  create_sha1_hash(hash_input, SIGNATURE_INPUT_LENGTH, hash);
  memcpy(target, hash, LENGTH_SIGNATURE);
}

static int mbedtls_base64_encode_url_safe(
    unsigned char* dst,
    size_t dlen,
    size_t* olen,
    const unsigned char* src,
    size_t slen
) {
  int ret = mbedtls_base64_encode(dst, dlen, olen, src, slen);
  if (ret != 0) {
    return ret;
  }
  for (size_t i = 0; i < *olen; i++) {
    if (dst[i] == '+') {
      dst[i] = '-';
    } else if (dst[i] == '/') {
      dst[i] = '_';
    }
  }
  return 0;
}

static int is_alpha_numeric(char c) {
  return (c >= 'A' && c <= 'Z') ||  // Uppercase letters
         (c >= 'a' && c <= 'z') ||  // Lowercase letters
         (c >= '0' && c <= '9');    // Base64 special characters
}

// Decodes PAYLOAD_BASE64_LENGTH web-safe Base64 characters in place; payload
// must have room for one padding byte after them.
static bool decode_payload(uint8_t* payload, uint8_t decoded_payload[PAYLOAD_RAW_LENGTH]) {
  // Convert web-safe base64 to standard base64
  payload[PAYLOAD_BASE64_LENGTH] = '=';  // add padding for base64
  for (size_t i = 0; i < PAYLOAD_BASE64_LENGTH; i++) {
    if (payload[i] == '-') {
      payload[i] = '+';
    } else if (payload[i] == '_') {
      payload[i] = '/';
    } else if (!is_alpha_numeric(payload[i])) {
      ESP_LOGE(RFID_TASK, "Invalid character in payload: %c", payload[i]);
      // fix invalid characters, so base64 decoding doesn't fail
      payload[i] = '0';
    }
  }

  size_t size_decoded = 0;
  int decode_error = mbedtls_base64_decode(
      decoded_payload, PAYLOAD_RAW_LENGTH, &size_decoded, payload, PAYLOAD_BASE64_LENGTH + 1
  );
  if (decode_error != 0) {
    ESP_LOGE(
        RFID_TASK, "Decoding payload failed. Error %d, decoded %d", decode_error, size_decoded
    );
    return false;
  } else if (size_decoded != PAYLOAD_RAW_LENGTH) {
    ESP_LOGE(RFID_TASK, "Decoded payload has wrong size %d", size_decoded);
    ESP_LOG_BUFFER_HEX(RFID_TASK, decoded_payload, size_decoded);
    return false;
  }
  return true;
}

// Decodes and verifies a card image (prefix + Base64 payload, pages 8–14).
// Sets current_card once the payload is decoded, even if verification fails.
static event_t parse_card(uint8_t data[CARD_IMAGE_LENGTH], ultralight_card_info_t new_card) {
  uint8_t decoded_payload[PAYLOAD_RAW_LENGTH];
  if (!decode_payload(data + 4, decoded_payload)) {  // skip header
    return CARD_DETECTED_INVALID;
  }

  // read card type
  if (memcmp(data, "/$$/", 4) == 0) {
    new_card.type = REGULAR;
    ESP_LOGI(RFID_TASK, "Regular card detected");
  } else if (memcmp(data, "/$c/", 4) == 0) {
    new_card.type = CREW;
    ESP_LOGI(RFID_TASK, "Crew card detected");
  } else {
    ESP_LOGE(RFID_TASK, "Invalid prefix: %c%c%c%c", data[0], data[1], data[2], data[3]);
    return CARD_DETECTED_INVALID;
  }
  if (new_card.read_only) {
    // A Wallet pass has no tag UID; the signed ID is the one in its payload.
    memcpy(new_card.id, decoded_payload, LENGTH_ID);
  }

  // Only the ID: the rest of the payload, incl. its signature, is a credential.
  ESP_LOG_BUFFER_HEX(RFID_TASK, new_card.id, LENGTH_ID);

  memcpy(new_card.signature, decoded_payload + OFFSET_SIGNATURE, LENGTH_SIGNATURE);

  if (new_card.type == REGULAR) {
    // The value from the physical counter is stored in new_card, so that cards can be repaired
    // based on the actual counter value in write_card. The value from the payload is only used for
    // verification.
    if (!mfu_read_counter(0, &new_card.data.regular.counter)) {
      return CARD_DETECTED_NOT_READABLE;
    }
    new_card.data.regular.deposit = *(uint8_t*)(decoded_payload + OFFSET_DEPOSIT);
    memcpy(&new_card.data.regular.balance, decoded_payload + OFFSET_BALANCE, LENGTH_BALANCE);
  } else if (new_card.type == CREW) {
    memcpy(
        &new_card.data.crew.valid_until, decoded_payload + OFFSET_VALID_UNTIL, LENGTH_VALID_UNTIL
    );
  }

  // card was sucessfully read, but not yet verified
  current_card = new_card;

  if (new_card.type == REGULAR) {
    card_error_t error =
        validate_values(new_card.data.regular.balance, new_card.data.regular.deposit);
    if (error != NONE) {
      ESP_LOGE(RFID_TASK, "Card values invalid: %d", error);
      return CARD_DETECTED_INVALID;
    }

    // verify counter
    uint16_t counter_from_payload;
    memcpy(&counter_from_payload, decoded_payload + OFFSET_COUNTER, LENGTH_COUNTER);
    if (new_card.data.regular.counter != counter_from_payload) {
      ESP_LOGE(
          RFID_TASK,
          "Counter mismatch: %d (card) != %d (payload)",
          new_card.data.regular.counter,
          counter_from_payload
      );
      return CARD_DETECTED_SKIPPED_SECURITY;
    }
  }

  // verify signature
  uint8_t hash[LENGTH_SIGNATURE];
  calculate_signature_ultralight(hash, &new_card);
  if (memcmp(hash, new_card.signature, LENGTH_SIGNATURE) != 0) {
    // Never log hash: it is the valid signature for these card values.
    ESP_LOGE(RFID_TASK, "Signature mismatch: hash != signature");
    return CARD_DETECTED_SKIPPED_SECURITY;
  }

  return CARD_DETECTED_OK;
}

static event_t read_card(byte_array_t* uid) {
  ultralight_card_info_t new_card = {0};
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
    current_card = new_card;
    return CARD_DETECTED_UNINITIALIZED;
  }

  return parse_card(data, new_card);
}

// A Wallet pass carries the Base64 payload of a crew card (with or without
// its "=" padding) and is read as that card, except that it can't be written.
static event_t read_wallet_pass(const uint8_t* pass, size_t length) {
  if (length > 0 && pass[length - 1] == '=') {
    length--;
  }
  if (length != PAYLOAD_BASE64_LENGTH) {
    ESP_LOGE(RFID_TASK, "Wallet pass payload has wrong length %u", (unsigned)length);
    return CARD_DETECTED_INVALID;
  }
  uint8_t data[CARD_IMAGE_LENGTH] = "/$c/";
  memcpy(data + 4, pass, PAYLOAD_BASE64_LENGTH);
  return parse_card(data, (ultralight_card_info_t){.read_only = true});
}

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

static bool encode_payload(uint8_t* buffer, uint8_t* write_data) {
  size_t base64_len = PAYLOAD_BASE64_LENGTH + 2;
  if (mbedtls_base64_encode_url_safe(
          write_data, base64_len, &base64_len, buffer, PAYLOAD_RAW_LENGTH
      ) != 0) {
    ESP_LOGE(RFID_TASK, "Encoding payload failed");
    return false;
  }
  if (base64_len != PAYLOAD_BASE64_LENGTH + 1) {
    ESP_LOGE(RFID_TASK, "Base64 length mismatch: %d != %d", base64_len, PAYLOAD_BASE64_LENGTH);
    ESP_LOG_BUFFER_HEX(RFID_TASK, write_data, base64_len);
    return false;
  }
  write_data[PAYLOAD_BASE64_LENGTH] = 0xFE;  // override padding =
  return true;
}

static bool regular_card_payload(ultralight_card_info_t* card, uint8_t* write_data) {
  uint8_t buffer[PAYLOAD_RAW_LENGTH] = {0};
  memcpy(buffer, &card->id, LENGTH_ID);
  memcpy(buffer + OFFSET_COUNTER, &card->data.regular.counter, LENGTH_COUNTER);
  memcpy(buffer + OFFSET_DEPOSIT, &card->data.regular.deposit, LENGTH_DEPOSIT);
  memcpy(buffer + OFFSET_BALANCE, &card->data.regular.balance, LENGTH_BALANCE);
  calculate_signature_ultralight(buffer + OFFSET_SIGNATURE, card);
  return encode_payload(buffer, write_data);
}

static bool crew_card_payload(ultralight_card_info_t* card, uint8_t* write_data) {
  uint8_t buffer[PAYLOAD_RAW_LENGTH] = {0};
  memcpy(buffer, &card->id, LENGTH_ID);
  memcpy(buffer + OFFSET_VALID_UNTIL, &card->data.crew.valid_until, LENGTH_VALID_UNTIL);
  calculate_signature_ultralight(buffer + OFFSET_SIGNATURE, card);
  return encode_payload(buffer, write_data);
}

static bool authenticate_and_validate_pack(
    ultralight_card_info_t* card,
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

static bool regular_payload_has_valid_signature(const uint8_t* raw, const uint8_t* uid) {
  if (memcmp(raw, "/$$/", 4) != 0) {
    return false;
  }
  uint8_t encoded[PAYLOAD_BASE64_LENGTH + 1];
  memcpy(encoded, raw + 4, PAYLOAD_BASE64_LENGTH);
  encoded[PAYLOAD_BASE64_LENGTH] = '=';
  for (size_t i = 0; i < PAYLOAD_BASE64_LENGTH; i++) {
    if (encoded[i] == '-') {
      encoded[i] = '+';
    } else if (encoded[i] == '_') {
      encoded[i] = '/';
    } else if (!is_alpha_numeric(encoded[i])) {
      return false;
    }
  }

  uint8_t decoded[PAYLOAD_RAW_LENGTH];
  size_t decoded_length;
  if (mbedtls_base64_decode(
          decoded, sizeof(decoded), &decoded_length, encoded, sizeof(encoded)
      ) != 0 ||
      decoded_length != sizeof(decoded)) {
    return false;
  }
  ultralight_card_info_t card = {.type = REGULAR};
  memcpy(card.id, uid, LENGTH_ID);
  memcpy(&card.data.regular.counter, decoded + OFFSET_COUNTER, LENGTH_COUNTER);
  memcpy(&card.data.regular.balance, decoded + OFFSET_BALANCE, LENGTH_BALANCE);
  card.data.regular.deposit = decoded[OFFSET_DEPOSIT];
  uint8_t signature[LENGTH_SIGNATURE];
  calculate_signature_ultralight(signature, &card);
  return memcmp(signature, decoded + OFFSET_SIGNATURE, sizeof(signature)) == 0;
}

static bool regular_payload_matches_pending(
    const uint8_t* observed,
    const uint8_t* intended,
    const ultralight_card_info_t* baseline,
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

static bool write_card(ultralight_card_info_t* card, const ultralight_card_info_t* baseline) {
  if (card->type == REGULAR &&
      (baseline->type != REGULAR || !baseline->raw_payload_valid ||
       memcmp(card->id, baseline->id, LENGTH_ID) != 0 ||
       (uint32_t)card->data.regular.counter != (uint32_t)baseline->data.regular.counter + 1)) {
    ESP_LOGE(RFID_TASK, "Invalid pending transaction baseline or counter transition");
    return false;
  }

  // A card can disappear or change between immediate retries. Confirm identity
  // again before authentication, rather than relying on the cached current_card.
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

static bool initialize_card(ultralight_card_info_t* card, bool is_uninitialized) {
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

  uint8_t write_data[PAYLOAD_BASE64_LENGTH + 1];
  if (card->type == REGULAR) {
    regular_card_payload(card, write_data);
  } else if (card->type == CREW) {
    crew_card_payload(card, write_data);
  } else {
    ESP_LOGE(RFID_TASK, "Invalid card type");
    return false;
  }
  for (size_t i = 0; i < sizeof(write_data) / 4; i++) {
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

bool is_old_card(byte_array_t* uid) {
  if (uid->length == 4) {
    uint8_t buffer[16];
    uint8_t block_addr = 4;

    if (mfc_authenticate_block(uid->bytes, uid->length, block_addr, 0, NDEF_KEY_A) &&
        mfc_read_data_block(block_addr, buffer) && memcmp(buffer, PAGE_4, sizeof(PAGE_4)) == 0) {
      ESP_LOGI(RFID_TASK, "Old card present");
      return true;
    }
  }
  return false;
}

void rfid(void* params) {
  // if (!pn532_init(35, 37, 48, 47, I2C_NUM_1)) {  // RevA
  if (!pn532_init(39, 38, 48, 47, I2C_NUM_0)) {  // RevE
    ESP_LOGE(RFID_TASK, "PN532 init failed");
    trigger_event(FATAL_ERROR);
  }

  if (!pn532_sam_configuration()) {
    ESP_LOGE(RFID_TASK, "SAM configuration failed");
    trigger_event(FATAL_ERROR);
  }

  // Poll once per InListPassiveTarget instead of blocking inside the PN532, so
  // the VAS ECP frame can go out between polls. iPhones only present a pass
  // after seeing it.
  if (!pn532_set_rf_field(true) || !pn532_set_passive_activation_retries(0x00)) {
    ESP_LOGE(RFID_TASK, "RF configuration failed");
  }

  vas_load_key();

  uint32_t versiondata = pn532_get_firmware_version();
  // Got ok data, print it out!
  ESP_LOGI(RFID_TASK, "Found chip PN5%lx", (versiondata >> 24) & 0xFF);
  ESP_LOGI(
      RFID_TASK, "Firmware ver. %ld.%ld", (versiondata >> 16) & 0xFF, (versiondata >> 8) & 0xFF
  );

  byte_array_t uid = {};

  xEventGroupSetBits(event_group, RFID_INITIALIZED);
  ESP_LOGI(RFID_TASK, "Start scanning for tags");
  int64_t card_seen_at = 0;

  while (1) {
    if (card_seen_at > 0) {
      iso14443a_in_deselect();
      while (iso14443a_in_auto_poll(1)) {
        taskYIELD();
      }
      // card removed
      int64_t card_seen_for = (esp_timer_get_time() - card_seen_at) / 1000;
      ESP_LOGI(RFID_TASK, "card seen for %lld", card_seen_for);
      card_seen_at = 0;
      vTaskDelay(
          (card_seen_for < MINIMUM_CARD_TIME ? (MINIMUM_CARD_TIME - card_seen_for) : 0) /
          portTICK_PERIOD_MS
      );
      trigger_event(CARD_REMOVED);
    }

    // wait for card
    vas_send_ecp();
    // Bounded, so an unresponsive PN532 gets resynchronized instead of
    // blocking the task forever.
    if (!iso14443a_read_passive_target_id(
            PN532_MIFARE_ISO14443A, uid.bytes, &uid.length, RFID_POLL_TIMEOUT
        )) {
      vTaskDelay(RFID_POLL_INTERVAL / portTICK_PERIOD_MS);
      continue;
    }

    ESP_LOGI(RFID_TASK, "Card detected:");
    ESP_LOG_BUFFER_HEX(RFID_TASK, uid.bytes, uid.length);

    uint8_t pass[VAS_PAYLOAD_SIZE];
    size_t pass_length = 0;
    vas_result_t vas = vas_read(pass, &pass_length);
    if (vas != VAS_NOT_PRESENT) {
      // Deselect ends the VAS transaction so the next poll can find the phone
      // again. While it waits for authentication, re-poll right away. After a
      // finished read, dropping the field shows the checkmark and the pause
      // keeps the phone from being read again straight away. Only a decrypted
      // pass sends a card event, and so the CARD_REMOVED that ends it.
      iso14443a_in_deselect();
      if (vas == VAS_RETRY) {
        vTaskDelay(RFID_POLL_INTERVAL / portTICK_PERIOD_MS);
        continue;
      }
      bool pass_read = vas == VAS_PASS_READ;
      if (pass_read) {
        trigger_event(read_wallet_pass(pass, pass_length));
      }
      // VAS (software ECDH) is the deepest path on this task; this shows how
      // much of the RFID task stack it leaves unused.
      ESP_LOGI(
          RFID_TASK,
          "Stack headroom after VAS read: %u bytes",
          (unsigned)uxTaskGetStackHighWaterMark(NULL)
      );
      pn532_set_rf_field(false);
      vTaskDelay(VAS_COOLDOWN / portTICK_PERIOD_MS);
      pn532_set_rf_field(true);
      if (pass_read) {
        trigger_event(CARD_REMOVED);
      }
      continue;
    }

    card_seen_at = esp_timer_get_time();

    if (is_old_card(&uid)) {
      trigger_event(CARD_DETECTED_OLD_CARD);
      continue;
    }

    if (uid.length != 7) {
      ESP_LOGE(RFID_TASK, "Invalid UID length: %d", uid.length);
      continue;
    }

    ESP_LOGI(RFID_TASK, "New card present");
    event_t read_status = read_card(&uid);
    if (read_status == CARD_DETECTED_NOT_READABLE) {
      ESP_LOGE(RFID_TASK, "Reading card failed");
      continue;
    }
    trigger_event(read_status);

    if (current_state.mode != WRITE_CARD && current_state.mode != WRITE_CARD_INITIALIZE) {
      continue;
    }

    if (memcmp(uid.bytes, current_state.data_to_write.id, LENGTH_ID) != 0) {
      ESP_LOGE(RFID_TASK, "Card changed during write process");
      continue;
    }

    // Readback updates current_card; neither it nor a retry may replace the
    // original transaction baseline and target.
    ultralight_card_info_t target = current_state.data_to_write;
    ultralight_card_info_t baseline = current_state.data_before_write;
    mode_type write_mode = current_state.mode;
    bool success = false;
    for (int i = 0; i < 3; i++) {
      if (i > 0) {
        vTaskDelay(100 / portTICK_PERIOD_MS);
        ESP_LOGI(RFID_TASK, "Retrying... (%d)", i);
      }
      if (current_state.mode != write_mode) {
        break;
      }

      bool write_ok;
      if (write_mode == WRITE_CARD_INITIALIZE) {
        write_ok = initialize_card(&target, read_status == CARD_DETECTED_UNINITIALIZED);
      } else {
        write_ok = write_card(&target, &baseline);
      }

      if (!write_ok) {
        ESP_LOGE(RFID_TASK, "Writing card failed");
        continue;
      }
      ESP_LOGI(RFID_TASK, "Card written successfully");

      // verify by re-reading
      if (read_card(&uid) != CARD_DETECTED_OK) {
        ESP_LOGE(RFID_TASK, "Rereading card failed");
        continue;
      }

      if (current_card.type != target.type || memcmp(current_card.id, target.id, LENGTH_ID) != 0 ||
          (target.type == REGULAR &&
           current_card.data.regular.counter != target.data.regular.counter)) {
        ESP_LOGE(RFID_TASK, "Reread identity, type or counter differs from pending target");
        continue;
      }

      if (current_card.type == REGULAR &&
          (current_card.data.regular.deposit != target.data.regular.deposit ||
           current_card.data.regular.balance != target.data.regular.balance)) {
        // reread mismatch
        ESP_LOGE(
            RFID_TASK,
            "Reread mismatch: Balance (%d != %d), deposit (%d != %d)",
            current_card.data.regular.balance,
            target.data.regular.balance,
            current_card.data.regular.deposit,
            target.data.regular.deposit
        );
        continue;
      } else if (current_card.type == CREW &&
                 current_card.data.crew.valid_until != target.data.crew.valid_until) {
        // reread mismatch
        ESP_LOGE(
            RFID_TASK,
            "Reread mismatch: Valid until (%d != %d)",
            current_card.data.crew.valid_until,
            target.data.crew.valid_until
        );
        continue;
      }

      success = true;
      break;
    }

    trigger_event(success ? WRITE_SUCCESSFUL : WRITE_UNSUCCESSFUL);
  }
}
