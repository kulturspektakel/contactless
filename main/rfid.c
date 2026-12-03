#include "rfid.h"
#include <esp_log.h>
#include <mbedtls/base64.h>
#include <stdbool.h>
#include <string.h>
#include "constant_time_internal.h"
#include "esp_timer.h"
#include "ev1.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http_auth_headers.h"
#include "local_config.h"
#include "mbedtls/sha1.h"
#include "ntag424.h"
#include "pn532.h"
#include "event_group.h"
#include "state_machine.h"
#include "vas.h"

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
card_info_t current_card = {0};

// ms the screen of the last card event (balance, error) stays up at least,
// counted from when the event was sent: a write's result comes up only after
// the write
#define MINIMUM_CARD_TIME 2000
#define RFID_POLL_INTERVAL 100  // ms between polls while no card is present
#define RFID_POLL_TIMEOUT 500   // ms; one activation attempt answers well within this
#define VAS_COOLDOWN 3000       // ms with the field off after an Apple VAS read
// ms a card that dropped out (moved, or a sticker lost power) may take to come
// back within the same presentation; a read's or a write's retries share it
#define CARD_RECOVERY_WINDOW 1500
#define CARD_RECOVERY_POLL_INTERVAL 30  // ms between polls while waiting for it
#define CARD_RETRIES 2                  // further attempts after a failed read or write
#define OFFSET_COUNTER LENGTH_ID
#define OFFSET_VALID_UNTIL LENGTH_ID
#define OFFSET_DEPOSIT LENGTH_ID + LENGTH_COUNTER
#define OFFSET_BALANCE LENGTH_ID + LENGTH_COUNTER + LENGTH_DEPOSIT
#define OFFSET_SIGNATURE LENGTH_ID + LENGTH_COUNTER + LENGTH_DEPOSIT + LENGTH_BALANCE

#define PAYLOAD_RAW_LENGTH \
  LENGTH_ID + LENGTH_COUNTER + LENGTH_DEPOSIT + LENGTH_BALANCE + LENGTH_SIGNATURE

#define SIGNATURE_INPUT_LENGTH \
  LENGTH_ID + LENGTH_COUNTER + LENGTH_DEPOSIT + LENGTH_BALANCE + SALT_LENGTH

static void calculate_signature_ultralight(uint8_t target[LENGTH_SIGNATURE], card_info_t* card) {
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

// Decodes and verifies a card image (prefix + Base64 payload). See rfid.h.
event_t parse_card(
    uint8_t data[CARD_IMAGE_LENGTH],
    card_info_t new_card,
    const uint16_t* hardware_counter,
    card_info_t* card
) {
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
    if (hardware_counter != NULL) {
      // The value from the physical counter is stored in new_card, so that cards can be repaired
      // based on the actual counter value in ev1_write_card. The value from the payload is only
      // used for verification.
      new_card.data.regular.counter = *hardware_counter;
    } else {
      memcpy(&new_card.data.regular.counter, decoded_payload + OFFSET_COUNTER, LENGTH_COUNTER);
    }
    new_card.data.regular.deposit = *(uint8_t*)(decoded_payload + OFFSET_DEPOSIT);
    memcpy(&new_card.data.regular.balance, decoded_payload + OFFSET_BALANCE, LENGTH_BALANCE);
  } else if (new_card.type == CREW) {
    memcpy(
        &new_card.data.crew.valid_until, decoded_payload + OFFSET_VALID_UNTIL, LENGTH_VALID_UNTIL
    );
  }

  // card was sucessfully read, but not yet verified
  *card = new_card;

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

// A Wallet pass carries the Base64 payload of a crew card (with or without
// its "=" padding) and is read as that card, except that it can't be written.
static event_t read_wallet_pass(const uint8_t* pass, size_t length, card_info_t* card) {
  if (length > 0 && pass[length - 1] == '=') {
    length--;
  }
  if (length != PAYLOAD_BASE64_LENGTH) {
    ESP_LOGE(RFID_TASK, "Wallet pass payload has wrong length %u", (unsigned)length);
    return CARD_DETECTED_INVALID;
  }
  uint8_t data[CARD_IMAGE_LENGTH] = "/$c/";
  memcpy(data + 4, pass, PAYLOAD_BASE64_LENGTH);
  return parse_card(data, (card_info_t){.read_only = true}, NULL, card);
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

bool regular_card_payload(card_info_t* card, uint8_t* write_data) {
  uint8_t buffer[PAYLOAD_RAW_LENGTH] = {0};
  memcpy(buffer, &card->id, LENGTH_ID);
  memcpy(buffer + OFFSET_COUNTER, &card->data.regular.counter, LENGTH_COUNTER);
  memcpy(buffer + OFFSET_DEPOSIT, &card->data.regular.deposit, LENGTH_DEPOSIT);
  memcpy(buffer + OFFSET_BALANCE, &card->data.regular.balance, LENGTH_BALANCE);
  calculate_signature_ultralight(buffer + OFFSET_SIGNATURE, card);
  return encode_payload(buffer, write_data);
}

bool crew_card_payload(card_info_t* card, uint8_t* write_data) {
  uint8_t buffer[PAYLOAD_RAW_LENGTH] = {0};
  memcpy(buffer, &card->id, LENGTH_ID);
  memcpy(buffer + OFFSET_VALID_UNTIL, &card->data.crew.valid_until, LENGTH_VALID_UNTIL);
  calculate_signature_ultralight(buffer + OFFSET_SIGNATURE, card);
  return encode_payload(buffer, write_data);
}

bool regular_payload_has_valid_signature(const uint8_t* raw, const uint8_t* uid) {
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
  card_info_t card = {.type = REGULAR};
  memcpy(card.id, uid, LENGTH_ID);
  memcpy(&card.data.regular.counter, decoded + OFFSET_COUNTER, LENGTH_COUNTER);
  memcpy(&card.data.regular.balance, decoded + OFFSET_BALANCE, LENGTH_BALANCE);
  card.data.regular.deposit = decoded[OFFSET_DEPOSIT];
  uint8_t signature[LENGTH_SIGNATURE];
  calculate_signature_ultralight(signature, &card);
  return memcmp(signature, decoded + OFFSET_SIGNATURE, sizeof(signature)) == 0;
}

// Chip driver dispatch. A read picks the driver by the target's SAK and
// records the chip in the card; init and write use that recorded chip.
static event_t read_card(byte_array_t* uid, card_info_t* card) {
  // ISO-DEP: an NTAG 424 DNA, or a phone that isn't presenting a VAS pass.
  if (iso14443a_last_sak() & 0x20) {
    return ntag424_read_card(uid, card);
  }
  return ev1_read_card(uid, card);
}

// Targets a card driver handles, as opposed to a phone that isn't presenting
// a pass: only for these is a failed read worth retrying.
static bool target_is_card(void) {
  return !(iso14443a_last_sak() & 0x20) || ntag424_recognized();
}

static bool initialize_card(card_info_t* target, bool is_uninitialized) {
  return target->chip == CHIP_NTAG424 ? ntag424_initialize_card(target, is_uninitialized)
                                      : ev1_initialize_card(target, is_uninitialized);
}

static bool write_card(card_info_t* target, const card_info_t* baseline) {
  // A regular-card write must continue the exact card state it was computed
  // from: same card and chip, a captured raw image, counter + 1.
  if (target->type == REGULAR &&
      (baseline->type != REGULAR || !baseline->raw_payload_valid ||
       baseline->chip != target->chip || memcmp(target->id, baseline->id, LENGTH_ID) != 0 ||
       (uint32_t)target->data.regular.counter != (uint32_t)baseline->data.regular.counter + 1)) {
    ESP_LOGE(RFID_TASK, "Invalid pending transaction baseline or counter transition");
    return false;
  }
  return target->chip == CHIP_NTAG424 ? ntag424_write_card(target, baseline)
                                      : ev1_write_card(target, baseline);
}

// Brings back a card that stopped answering. A short RF field reset restarts
// it from a clean state, whatever it was in; then its UID is polled for until
// the deadline (esp_timer time). Any other card is ignored.
static bool reacquire_card(const byte_array_t* uid, int64_t deadline) {
  pn532_set_rf_field(false);
  vTaskDelay(20 / portTICK_PERIOD_MS);  // long enough for the card to lose power
  pn532_set_rf_field(true);
  do {
    byte_array_t polled = {0};
    if (iso14443a_read_passive_target_id(
            PN532_MIFARE_ISO14443A, polled.bytes, &polled.length, I2C_READ_TIMEOUT
        ) &&
        polled.length == uid->length && memcmp(polled.bytes, uid->bytes, uid->length) == 0) {
      ESP_LOGI(RFID_TASK, "Card is back");
      return true;
    }
    vTaskDelay(CARD_RECOVERY_POLL_INTERVAL / portTICK_PERIOD_MS);
  } while (esp_timer_get_time() < deadline);
  ESP_LOGW(RFID_TASK, "Card did not come back");
  return false;
}

// reacquire_card() within a recovery window that starts with the first
// failure; *deadline is 0 until then.
static bool recover_card(const byte_array_t* uid, int64_t* deadline) {
  if (*deadline == 0) {
    *deadline = esp_timer_get_time() + CARD_RECOVERY_WINDOW * 1000;
  }
  return reacquire_card(uid, *deadline);
}

// Waits until the card has left the field.
static void wait_for_removal(void) {
  iso14443a_in_deselect();
  while (iso14443a_in_auto_poll(1)) {
    taskYIELD();
  }
}

// Handles the inlisted target if it is an Apple VAS device. Returns false
// for anything else, which then goes through the card flow.
static bool handle_wallet_pass(void) {
  if (target_is_card()) {
    return false;
  }
  uint8_t pass[VAS_PAYLOAD_SIZE];
  size_t pass_length = 0;
  vas_result_t vas = vas_read(pass, &pass_length);
  if (vas == VAS_NOT_PRESENT) {
    return false;
  }
  // Deselect ends the VAS transaction so the next poll can find the phone
  // again. While it waits for authentication, or after it stopped answering,
  // re-poll right away. After a
  // finished read, dropping the field shows the checkmark and the pause
  // keeps the phone from being read again straight away. Only a decrypted
  // pass sends a card event, and so the CARD_REMOVED that ends it.
  iso14443a_in_deselect();
  if (vas == VAS_RETRY) {
    vTaskDelay(RFID_POLL_INTERVAL / portTICK_PERIOD_MS);
    return true;
  }
  bool pass_read = vas == VAS_PASS_READ;
  if (pass_read) {
    trigger_event(read_wallet_pass(pass, pass_length, &current_card));
  }
  pn532_set_rf_field(false);
  vTaskDelay(VAS_COOLDOWN / portTICK_PERIOD_MS);
  pn532_set_rf_field(true);
  if (pass_read) {
    trigger_event(CARD_REMOVED);
  }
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
  ntag424_load_key();

  uint32_t versiondata = pn532_get_firmware_version();
  // Got ok data, print it out!
  ESP_LOGI(RFID_TASK, "Found chip PN5%lx", (versiondata >> 24) & 0xFF);
  ESP_LOGI(
      RFID_TASK, "Firmware ver. %ld.%ld", (versiondata >> 16) & 0xFF, (versiondata >> 8) & 0xFF
  );

  byte_array_t uid = {};

  xEventGroupSetBits(event_group, RFID_INITIALIZED);
  ESP_LOGI(RFID_TASK, "Start scanning for tags");
  // When the last card event was sent; 0 if this presentation sent none.
  int64_t shown_since = 0;

  while (1) {
    if (shown_since > 0) {
      wait_for_removal();
      int64_t shown_for = (esp_timer_get_time() - shown_since) / 1000;
      ESP_LOGI(RFID_TASK, "card event shown for %lld ms", shown_for);
      shown_since = 0;
      vTaskDelay(
          (shown_for < MINIMUM_CARD_TIME ? (MINIMUM_CARD_TIME - shown_for) : 0) /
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

    if (handle_wallet_pass()) {
      continue;
    }

    if (is_old_card(&uid)) {
      trigger_event(CARD_DETECTED_OLD_CARD);
      shown_since = esp_timer_get_time();
      continue;
    }

    // Until a card event is sent, nothing is shown: a target that fails here
    // only has to leave, without the minimum display time or CARD_REMOVED.
    if (uid.length != 7) {
      ESP_LOGE(RFID_TASK, "Invalid UID length: %d", uid.length);
      wait_for_removal();
      continue;
    }

    ESP_LOGI(RFID_TASK, "New card present");
    event_t read_status = read_card(&uid, &current_card);
    // A card (not a phone) that dropped out mid-read is brought back and read
    // again.
    int64_t recovery_deadline = 0;
    for (int i = 0; i < CARD_RETRIES && read_status == CARD_DETECTED_NOT_READABLE &&
                    target_is_card() && recover_card(&uid, &recovery_deadline);
         i++) {
      ESP_LOGI(RFID_TASK, "Reading again (%d)", i + 1);
      read_status = read_card(&uid, &current_card);
    }
    if (read_status == CARD_DETECTED_NOT_READABLE) {
      ESP_LOGE(RFID_TASK, "Reading card failed");
      wait_for_removal();
      continue;
    }
    trigger_event(read_status);
    shown_since = esp_timer_get_time();

    if (current_state.mode != WRITE_CARD && current_state.mode != WRITE_CARD_INITIALIZE) {
      continue;
    }

    if (memcmp(uid.bytes, current_state.data_to_write.id, LENGTH_ID) != 0) {
      ESP_LOGE(RFID_TASK, "Card changed during write process");
      continue;
    }

    // Readback updates current_card; neither it nor a retry may replace the
    // original transaction baseline and target.
    card_info_t target = current_state.data_to_write;
    card_info_t baseline = current_state.data_before_write;
    mode_type write_mode = current_state.mode;
    bool success = false;
    recovery_deadline = 0;
    for (int i = 0; i <= CARD_RETRIES; i++) {
      if (i > 0) {
        // The card may have dropped out: get it back on a fresh activation
        // instead of retrying a connection that no longer answers.
        if (!recover_card(&uid, &recovery_deadline)) {
          break;
        }
        ESP_LOGI(RFID_TASK, "Retrying... (%d)", i);
      }
      if (current_state.mode != write_mode) {
        break;
      }

      bool write_ok = write_mode == WRITE_CARD_INITIALIZE
                          ? initialize_card(&target, read_status == CARD_DETECTED_UNINITIALIZED)
                          : write_card(&target, &baseline);
      if (!write_ok) {
        ESP_LOGE(RFID_TASK, "Writing card failed");
        continue;
      }
      ESP_LOGI(RFID_TASK, "Card written successfully");

      // verify by re-reading; the state machine reads the result from current_card
      if (read_card(&uid, &current_card) != CARD_DETECTED_OK) {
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
    shown_since = esp_timer_get_time();  // the write's result replaces the read's
  }
}
