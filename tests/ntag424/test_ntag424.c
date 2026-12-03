/* Test the production NTAG 424 DNA driver against NXP's worked examples and a
 * simulated tag, not a copy of its protocol code. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdk.h"
#include "../../main/ntag424.c"

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "%s:%d: %s: %s\n", __FILE__, __LINE__, case_name, #expression); \
    exit(1); \
  } \
} while (0)

static const char *case_name;
static unsigned cases;

static void begin_case(const char *name) {
  case_name = name;
  ++cases;
}

/* ---- seams for what ntag424.c links against ---- */

card_info_t current_card;
static unsigned parse_calls;
static uint8_t parsed_image[CARD_IMAGE_LENGTH];

event_t parse_card(uint8_t data[CARD_IMAGE_LENGTH], card_info_t new_card,
                   const uint16_t *hardware_counter, card_info_t *card) {
  CHECK(hardware_counter == NULL);  // a 424 has no hardware counter
  memcpy(parsed_image, data, CARD_IMAGE_LENGTH);
  ++parse_calls;
  *card = new_card;
  return CARD_DETECTED_OK;
}

static char payload_char = 'A';
bool regular_card_payload(card_info_t *card, uint8_t *write_data) {
  (void)card;
  memset(write_data, payload_char, PAYLOAD_BASE64_LENGTH);
  write_data[PAYLOAD_BASE64_LENGTH] = 0xFE;
  write_data[PAYLOAD_BASE64_LENGTH + 1] = 0;
  return true;
}

esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *handle) {
  (void)name;
  (void)mode;
  (void)handle;
  return 1;
}
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length) {
  (void)handle;
  (void)key;
  (void)out;
  (void)length;
  return 1;
}
void nvs_close(nvs_handle_t handle) { (void)handle; }
const char *esp_err_to_name(esp_err_t err) {
  (void)err;
  return "stub";
}

// RndA for the AN12196 authentication vector; otherwise a fixed sequence.
static bool use_rnd_a_vector;
static uint8_t rnd_a_vector[16];
void esp_fill_random(void *buf, size_t len) {
  static uint32_t state = 0x12345678;
  if (use_rnd_a_vector && len == sizeof(rnd_a_vector)) {
    memcpy(buf, rnd_a_vector, len);
    return;
  }
  for (size_t i = 0; i < len; i++) {
    state = state * 1103515245u + 12345u;
    ((uint8_t *)buf)[i] = (uint8_t)(state >> 16);
  }
}

static size_t hex(const char *s, uint8_t *out) {
  size_t n = 0;
  while (s[0] && s[1]) {
    unsigned byte;
    CHECK(sscanf(s, "%2x", &byte) == 1);
    out[n++] = (uint8_t)byte;
    s += 2;
  }
  return n;
}

static bool equals_hex(const uint8_t *data, size_t length, const char *expected) {
  uint8_t bytes[64];
  return hex(expected, bytes) == length && memcmp(bytes, data, length) == 0;
}

/* ---- PN532 InDataExchange: a script of exact APDUs, or the simulated tag ---- */

typedef struct {
  const char *request;
  const char *response;
} exchange_t;

static const exchange_t *script;
static size_t script_length, script_index;

static void run_script(const exchange_t *exchanges, size_t count) {
  script = exchanges;
  script_length = count;
  script_index = 0;
}

static size_t tag_process(const uint8_t *apdu, size_t length, uint8_t *out);

// PN532 activation: a new tap starts a new one (see new_tap()).
static uint32_t activation;
uint32_t iso14443a_activation_id(void) { return activation; }
static uint8_t polled_ats[16];
static uint8_t polled_ats_length;
uint8_t iso14443a_last_ats(const uint8_t **ats) {
  *ats = polled_ats;
  return polled_ats_length;
}
static unsigned exchanges;

bool iso14443a_in_data_exchange(const uint8_t *send, uint8_t send_len, uint8_t *response,
                                uint16_t *response_len) {
  uint8_t out[300];
  size_t out_length;
  if (script != NULL) {
    CHECK(script_index < script_length);
    const exchange_t *exchange = &script[script_index++];
    uint8_t expected[300];
    size_t expected_length = hex(exchange->request, expected);
    CHECK(expected_length == send_len && memcmp(expected, send, send_len) == 0);
    out_length = hex(exchange->response, out);
  } else {
    ++exchanges;
    out_length = tag_process(send, send_len, out);
    if (out_length == 0) {
      return false;  // no answer: the tag left the field
    }
  }
  if (out_length > *response_len) {
    return false;
  }
  memcpy(response, out, out_length);
  *response_len = out_length;
  return true;
}

/* ---- simulated NTAG 424 DNA ---- */

typedef struct {
  uint8_t uid[7];
  uint8_t keys[KEY_COUNT][KEY_LENGTH];
  uint8_t versions[KEY_COUNT];
  uint8_t file_option;  // CommMode in bits 1..0
  uint8_t rights[2];    // ReadWrite|Change, Read|Write
  uint8_t ndef[256];
  int authenticated_key;  // -1: not authenticated
  session_t session;
  int pending;  // 1..2: GetVersion parts, 10: authentication part 2
  uint8_t pending_key;
  uint8_t rnd_b[16];
  int leave_at_change_key;  // the tag leaves the field on ChangeKey of this key, -1: never
  bool lose_write_response;  // apply the next WriteData, but don't answer it
  bool other_chip;  // GetVersion reports a different product
  unsigned writes;
  bool present;
} tag_t;

static tag_t tag;

// A new presentation: a new PN532 activation, and the tag starts without a
// session.
static void new_tap(void) {
  ++activation;
  tag.authenticated_key = -1;
  tag.pending = 0;
  tag.present = true;
}

static void blank_tag(void) {
  script = NULL;
  memset(&tag, 0, sizeof(tag));
  memcpy(tag.uid, "\x04\x11\x22\x33\x44\x55\x66", 7);
  tag.rights[0] = 0xE0;  // factory: ReadWrite free, Change Key 0
  tag.rights[1] = 0xEE;  // Read free, Write free
  tag.authenticated_key = -1;
  tag.leave_at_change_key = -1;
  new_tap();
}

static size_t reply(uint8_t *out, const uint8_t *data, size_t length, uint8_t sw1, uint8_t sw2) {
  if (length > 0) {
    memcpy(out, data, length);
  }
  out[length] = sw1;
  out[length + 1] = sw2;
  return length + 2;
}

static size_t tag_error(uint8_t *out, uint8_t code) {
  tag.authenticated_key = -1;  // any error ends the session
  tag.pending = 0;
  return reply(out, NULL, 0, 0x91, code);
}

// Verifies the command MAC; returns the length of the body before it, or -1.
static int verify_command_mac(uint8_t cmd, const uint8_t *body, size_t length) {
  uint8_t mac[MAC_LENGTH];
  if (length < MAC_LENGTH ||
      !session_mac(&tag.session, cmd, body, length - MAC_LENGTH, mac) ||
      memcmp(mac, body + length - MAC_LENGTH, MAC_LENGTH) != 0) {
    return -1;
  }
  return (int)(length - MAC_LENGTH);
}

static size_t secure_reply(uint8_t *out, const uint8_t *data, size_t length) {
  uint8_t buffer[200];
  tag.session.counter++;
  if (length > 0) {
    memcpy(buffer, data, length);
  }
  CHECK(session_mac(&tag.session, STATUS_OK, data, length, buffer + length));
  return reply(out, buffer, length + MAC_LENGTH, 0x91, 0x00);
}

static bool decrypt_command(const uint8_t *in, size_t length, uint8_t *out, size_t *out_length) {
  uint8_t iv[16] = {0xA5, 0x5A};
  memcpy(iv + 2, tag.session.ti, 4);
  iv[6] = tag.session.counter & 0xFF;
  iv[7] = tag.session.counter >> 8;
  if (length == 0 || length % 16 != 0 ||
      !aes_cbc(MBEDTLS_AES_ENCRYPT, tag.session.enc_key, ZERO_IV, iv, 16, iv) ||
      !aes_cbc(MBEDTLS_AES_DECRYPT, tag.session.enc_key, iv, in, length, out)) {
    return false;
  }
  size_t i = length;
  while (i > 0 && out[i - 1] == 0) {
    i--;
  }
  if (i == 0 || out[i - 1] != 0x80 || length - i >= 16) {
    return false;  // invalid padding method 2
  }
  *out_length = i - 1;
  return true;
}

// Datasheet §8.2.3.3: -1 denied, 0 CommMode.Plain, 1 the file's CommMode.
static int file_access(bool write) {
  int specific = write ? (tag.rights[1] & 0xF) : (tag.rights[1] >> 4);
  int read_write = tag.rights[0] >> 4;
  bool key_ok = tag.authenticated_key >= 0 &&
                (specific == tag.authenticated_key || read_write == tag.authenticated_key);
  if (key_ok) {
    return (tag.file_option & 3) == 1 ? 1 : 0;
  }
  return specific == 0xE || read_write == 0xE ? 0 : -1;
}

static size_t tag_authenticate_part2(const uint8_t *data, uint8_t *out) {
  const uint8_t *key = tag.keys[tag.pending_key];
  uint8_t plain[32], response[32] = {0}, encrypted[32], sv[32];
  tag.pending = 0;
  CHECK(aes_cbc(MBEDTLS_AES_DECRYPT, key, ZERO_IV, data, 32, plain));
  if (memcmp(plain + 16, tag.rnd_b + 1, 15) != 0 || plain[31] != tag.rnd_b[0]) {
    return tag_error(out, STATUS_AUTHENTICATION_ERROR);
  }
  const uint8_t *rnd_a = plain;
  esp_fill_random(tag.session.ti, 4);
  memcpy(response, tag.session.ti, 4);
  memcpy(response + 4, rnd_a + 1, 15);
  response[19] = rnd_a[0];
  CHECK(aes_cbc(MBEDTLS_AES_ENCRYPT, key, ZERO_IV, response, 32, encrypted));
  static const uint8_t header[] = {0xA5, 0x5A, 0x00, 0x01, 0x00, 0x80};
  memcpy(sv, header, sizeof(header));
  memcpy(sv + 6, rnd_a, 2);
  for (int i = 0; i < 6; i++) {
    sv[8 + i] = rnd_a[2 + i] ^ tag.rnd_b[i];
  }
  memcpy(sv + 14, tag.rnd_b + 6, 10);
  memcpy(sv + 24, rnd_a + 8, 8);
  CHECK(cmac(key, sv, 32, tag.session.enc_key));
  sv[0] = 0x5A;
  sv[1] = 0xA5;
  CHECK(cmac(key, sv, 32, tag.session.mac_key));
  tag.session.counter = 0;
  tag.authenticated_key = tag.pending_key;
  return reply(out, encrypted, 32, 0x91, 0x00);
}

static size_t tag_change_key(const uint8_t *data, size_t length, uint8_t *out) {
  if (tag.authenticated_key != 0) {
    return tag_error(out, STATUS_AUTHENTICATION_ERROR);
  }
  uint8_t key_no = data[0];
  if (key_no == tag.leave_at_change_key) {
    tag.present = false;
    return 0;
  }
  uint8_t plain[64];
  size_t plain_length;
  int body = verify_command_mac(CMD_CHANGE_KEY, data, length);
  if (body < 1 || !decrypt_command(data + 1, body - 1, plain, &plain_length)) {
    return tag_error(out, 0x1E);  // INTEGRITY_ERROR
  }
  if (key_no == 0) {
    if (plain_length != 17) {
      return tag_error(out, 0x7E);
    }
    memcpy(tag.keys[0], plain, 16);
    tag.versions[0] = plain[16];
    tag.authenticated_key = -1;  // changing the authentication key ends the session
    return reply(out, NULL, 0, 0x91, 0x00);
  }
  if (plain_length != 21) {
    return tag_error(out, 0x7E);
  }
  uint8_t new_key[16];
  for (int i = 0; i < 16; i++) {
    new_key[i] = plain[i] ^ tag.keys[key_no][i];
  }
  uint32_t crc = ~esp_rom_crc32_le(0, new_key, 16);
  uint8_t crc_bytes[4] = {crc, crc >> 8, crc >> 16, crc >> 24};
  if (memcmp(crc_bytes, plain + 17, 4) != 0) {
    return tag_error(out, 0x1E);
  }
  memcpy(tag.keys[key_no], new_key, 16);
  tag.versions[key_no] = plain[16];
  return secure_reply(out, NULL, 0);
}

static size_t tag_file_data(uint8_t cmd, const uint8_t *data, size_t length, uint8_t *out) {
  bool write = cmd == CMD_WRITE_DATA;
  int mode = file_access(write);
  if (mode < 0) {
    return tag_error(out, 0x9D);  // PERMISSION_DENIED
  }
  size_t body = length;
  if (tag.authenticated_key >= 0) {
    int b = mode == 1 ? verify_command_mac(cmd, data, length) : -1;
    if (b < 0) {
      return tag_error(out, 0x1E);  // the driver always MACs under authentication
    }
    body = (size_t)b;
  }
  if (data[0] != FILE_NDEF) {
    return tag_error(out, 0xF0);
  }
  size_t offset = data[1] | data[2] << 8 | data[3] << 16;
  size_t count = data[4] | data[5] << 8 | data[6] << 16;
  if (offset + count > sizeof(tag.ndef)) {
    return tag_error(out, 0xBE);
  }
  if (write) {
    if (body != 7 + count) {
      return tag_error(out, 0x7E);
    }
    memcpy(tag.ndef + offset, data + 7, count);
    ++tag.writes;
    if (tag.lose_write_response) {
      tag.lose_write_response = false;
      tag.session.counter++;
      return 0;
    }
    return secure_reply(out, NULL, 0);
  }
  return secure_reply(out, tag.ndef + offset, count);
}

static size_t tag_process(const uint8_t *apdu, size_t length, uint8_t *out) {
  if (!tag.present) {
    return 0;
  }
  if (apdu[0] == 0x00 && apdu[1] == 0xA4) {  // ISOSelectFile
    tag.authenticated_key = -1;
    tag.pending = 0;
    return reply(out, NULL, 0, 0x90, 0x00);
  }
  if (apdu[0] != 0x90) {
    return reply(out, NULL, 0, 0x6E, 0x00);
  }
  uint8_t cmd = apdu[1];
  const uint8_t *data = length > 5 ? apdu + 5 : NULL;
  size_t data_length = length > 5 ? apdu[4] : 0;

  if (cmd == CMD_GET_VERSION) {
    static const uint8_t ntag424[] = {0x04, 0x04, 0x08, 0x30, 0x00, 0x11, 0x05};
    static const uint8_t desfire[] = {0x04, 0x01, 0x01, 0x12, 0x00, 0x1A, 0x05};
    tag.pending = 1;
    return reply(out, tag.other_chip ? desfire : ntag424, 7, 0x91, 0xAF);
  }
  if (cmd == CMD_ADDITIONAL_FRAME && (tag.pending == 1 || tag.pending == 2)) {
    static const uint8_t software[] = {0x04, 0x04, 0x02, 0x01, 0x01, 0x11, 0x05};
    if (tag.pending++ == 1) {
      return reply(out, software, sizeof(software), 0x91, 0xAF);
    }
    uint8_t production[14] = {0};
    memcpy(production, tag.uid, 7);
    tag.pending = 0;
    return reply(out, production, sizeof(production), 0x91, 0x00);
  }
  if (cmd == CMD_GET_KEY_VERSION) {
    CHECK(tag.authenticated_key < 0);  // the driver only asks unauthenticated
    return reply(out, &tag.versions[data[0]], 1, 0x91, 0x00);
  }
  if (cmd == CMD_AUTHENTICATE_EV2_FIRST) {
    uint8_t encrypted[16];
    tag.pending = 10;
    tag.pending_key = data[0];
    tag.authenticated_key = -1;
    esp_fill_random(tag.rnd_b, 16);
    CHECK(aes_cbc(MBEDTLS_AES_ENCRYPT, tag.keys[tag.pending_key], ZERO_IV, tag.rnd_b, 16,
                  encrypted));
    return reply(out, encrypted, 16, 0x91, 0xAF);
  }
  if (cmd == CMD_ADDITIONAL_FRAME && tag.pending == 10) {
    return tag_authenticate_part2(data, out);
  }
  if (cmd == CMD_CHANGE_FILE_SETTINGS) {
    if (tag.authenticated_key < 0 || tag.authenticated_key != (tag.rights[0] & 0xF)) {
      return tag_error(out, 0x9D);
    }
    uint8_t plain[64];
    size_t plain_length;
    int body = verify_command_mac(cmd, data, data_length);
    if (body < 1 || !decrypt_command(data + 1, body - 1, plain, &plain_length) ||
        plain_length != 3) {
      return tag_error(out, 0x1E);
    }
    tag.file_option = plain[0];
    tag.rights[0] = plain[1];
    tag.rights[1] = plain[2];
    return secure_reply(out, NULL, 0);
  }
  if (cmd == CMD_CHANGE_KEY) {
    return tag_change_key(data, data_length, out);
  }
  if (cmd == CMD_WRITE_DATA || cmd == CMD_READ_DATA) {
    return tag_file_data(cmd, data, data_length, out);
  }
  return tag_error(out, 0x1C);  // ILLEGAL_COMMAND_CODE
}

static bool all_keys_derived(void) {
  for (uint8_t i = 0; i < KEY_COUNT; i++) {
    uint8_t key[KEY_LENGTH];
    if (!derive_key(tag.uid, i, key) || memcmp(key, tag.keys[i], KEY_LENGTH) != 0 ||
        tag.versions[i] != KEY_VERSION) {
      return false;
    }
  }
  return true;
}

/* ---- AN12196 Rev. 2.0 worked examples ---- */

static void test_an12196_vectors(void) {
  begin_case("ChangeKey CRC32 of the new key (Table 25 step 7)");
  {
    uint8_t key[16];
    hex("F3847D627727ED3BC9C4CC050489B966", key);
    uint32_t crc = ~esp_rom_crc32_le(0, key, 16);
    uint8_t bytes[4] = {crc, crc >> 8, crc >> 16, crc >> 24};
    CHECK(equals_hex(bytes, 4, "789DFADC"));
  }

  static const exchange_t select_and_version[] = {
      {"00A4040C07D276000085010100", "9000"},
      {"9060000000", "0404083000110591AF"},
      {"90AF000000", "0404020101110591AF"},
      {"90AF000000", "04968CAA5C5E80CD65935D4021189100"},
  };
  uint8_t uid[7];
  begin_case("SELECT and GetVersion confirm the UID (Tables 9, 12)");
  hex("04968CAA5C5E80", uid);
  run_script(select_and_version, 4);
  CHECK(select_ndef_application() && confirm_card(uid) && script_index == 4);

  begin_case("GetVersion with another UID is rejected");
  uid[6] ^= 1;
  run_script(select_and_version, 4);
  CHECK(!(select_ndef_application() && confirm_card(uid)));

  begin_case("GetKeyVersion without authentication");
  static const exchange_t key_version_script[] = {{"90640000010000", "019100"}};
  run_script(key_version_script, 1);
  CHECK(key_version(0) == 1);

  static const exchange_t authentication[] = {
      {"9071000002000000", "A04C124213C186F22399D33AC2A3021591AF"},
      {"90AF00002035C3E05A752E0144BAC0DE51C1F22C56B34408A23D8AEA266CAB947EA8E0118D00",
       "3FA64DB5446D1F34CD6EA311167F5E4985B89690C04A05F17FA7AB2F081206639100"},
  };
  session_t session;
  begin_case("AuthenticateEV2First and session keys (Table 14)");
  hex("13C5DB8A5930439FC3DEF9A4C675360F", rnd_a_vector);
  use_rnd_a_vector = true;
  run_script(authentication, 2);
  CHECK(authenticate(&session, 0, FACTORY_KEY) == STATUS_OK && script_index == 2);
  use_rnd_a_vector = false;
  CHECK(equals_hex(session.ti, 4, "9D00C4DF"));
  CHECK(equals_hex(session.enc_key, 16, "1309C877509E5A215007FF0ED19CA564"));
  CHECK(equals_hex(session.mac_key, 16, "4C6626F5E72EA694202139295C7A7FC7"));
  CHECK(session.counter == 0);

  begin_case("wrong key is reported as AUTHENTICATION_ERROR");
  static const exchange_t wrong_key[] = {
      {"9071000002000000", "A04C124213C186F22399D33AC2A3021591AF"},
      {"90AF00002035C3E05A752E0144BAC0DE51C1F22C56B34408A23D8AEA266CAB947EA8E0118D00", "91AE"},
  };
  session_t failed;
  use_rnd_a_vector = true;
  run_script(wrong_key, 2);
  CHECK(authenticate(&failed, 0, FACTORY_KEY) == STATUS_AUTHENTICATION_ERROR);
  use_rnd_a_vector = false;

  uint8_t settings[15];
  hex("4000E0C1F121200000430000430000", settings);
  uint8_t file = 2;
  begin_case("ChangeFileSettings in CommMode.Full with response MAC (Table 18)");
  session.counter = 1;
  static const exchange_t change_settings[] = {
      {"905F0000190261B6D97903566E84C3AE5274467E89EAD799B7C1A0EF7A0400",
       "57BFF87B1241E93D9100"},
  };
  run_script(change_settings, 1);
  CHECK(secure_command(&session, CMD_CHANGE_FILE_SETTINGS, &file, 1, settings, 15, true, true,
                       NULL, 0));
  CHECK(session.counter == 2);

  begin_case("a tampered response MAC is rejected");
  session.counter = 1;
  static const exchange_t tampered[] = {
      {"905F0000190261B6D97903566E84C3AE5274467E89EAD799B7C1A0EF7A0400",
       "57BFF87B1241E93E9100"},
  };
  run_script(tampered, 1);
  CHECK(!secure_command(&session, CMD_CHANGE_FILE_SETTINGS, &file, 1, settings, 15, true, true,
                        NULL, 0));

  begin_case("CommMode.MAC command with MAC'd response data (Table 7)");
  {
    session_t mac_session = {.counter = 0};
    hex("8248134A386E86EB7FAF54A52E536CB6", mac_session.mac_key);
    hex("7A21085E", mac_session.ti);
    uint8_t response[25];
    static const exchange_t get_file_settings[] = {
        {"90F5000009026597A457C8CD442C00",
         "0040EEEE000100D1FE001F00004400004400002000006A00002A474282E7A479869100"},
    };
    run_script(get_file_settings, 1);
    CHECK(secure_command(&mac_session, 0xF5, &file, 1, NULL, 0, false, true, response,
                         sizeof(response)));
    CHECK(equals_hex(response, 25, "0040EEEE000100D1FE001F00004400004400002000006A0000"));
  }

  session_t key_session = {.counter = 2};
  hex("5529860B2FC5FB6154B7F28361D30BF9", key_session.mac_key);
  hex("4CF3CB41A22583A61E89B158D252FC53", key_session.enc_key);
  hex("7614281A", key_session.ti);
  static const exchange_t change_keys[] = {
      {"90C4000029022CF362B7BF4311FF3BE1DAA295E8C68DE09050560D19B9E16C2393AE9CD1FAC75D0CE20BC"
       "D1D06E600",
       "203BB55D1089D5879100"},
      {"90C400002900C0EB4DEEFEDDF0B513A03A95A75491818580503190D4D05053FF75668A01D6FDA6610234"
       "BDED643200",
       "9100"},
  };
  uint8_t new_key[16];
  begin_case("ChangeKey of another key (Table 25)");
  run_script(change_keys, 2);
  hex("F3847D627727ED3BC9C4CC050489B966", new_key);
  CHECK(change_key(&key_session, 2, new_key) && key_session.counter == 3);

  begin_case("ChangeKey of Key 0 ends the session without a response MAC (Table 26)");
  hex("5004BF991F408672B1EF00F08F9E8647", new_key);
  CHECK(change_key(&key_session, 0, new_key) && script_index == 2);
  script = NULL;
}

/* ---- key derivation and NDEF layout ---- */

// AN10922 AES-128 diversification written out (subkeys, padding to 32 bytes,
// K2 on the last block), to check derive_key's plain-CMAC shortcut.
static void an10922_reference(const uint8_t key[16], const uint8_t *m, size_t m_length,
                              uint8_t out[16]) {
  uint8_t l[16], k1[16], k2[16], d[32] = {0x01}, mac[32];
  CHECK(m_length + 1 < 32);
  CHECK(aes_cbc(MBEDTLS_AES_ENCRYPT, key, ZERO_IV, ZERO_IV, 16, l));
  for (int i = 0; i < 16; i++) {
    k1[i] = (uint8_t)(l[i] << 1 | (i < 15 ? l[i + 1] >> 7 : 0));
  }
  if (l[0] & 0x80) {
    k1[15] ^= 0x87;
  }
  for (int i = 0; i < 16; i++) {
    k2[i] = (uint8_t)(k1[i] << 1 | (i < 15 ? k1[i + 1] >> 7 : 0));
  }
  if (k1[0] & 0x80) {
    k2[15] ^= 0x87;
  }
  memcpy(d + 1, m, m_length);
  d[1 + m_length] = 0x80;
  for (int i = 0; i < 16; i++) {
    d[16 + i] ^= k2[i];
  }
  CHECK(aes_cbc(MBEDTLS_AES_ENCRYPT, key, ZERO_IV, d, 32, mac));
  memcpy(out, mac + 16, 16);
}

static void test_keys_and_layout(void) {
  begin_case("derive_key equals the AN10922 reference for every slot");
  hex("C8EE97FD8B00185EDC7598D7FEBC818A", master_key);
  uint8_t uid[7], m[DIVERSIFICATION_INPUT_LENGTH - 1], key[16], reference[16], key_0[16];
  hex("04968CAA5C5E80", uid);
  for (uint8_t i = 0; i < KEY_COUNT; i++) {
    memcpy(m, uid, 7);
    m[7] = i;
    memcpy(m + 8, DIVERSIFICATION_LABEL, sizeof(DIVERSIFICATION_LABEL) - 1);
    an10922_reference(master_key, m, sizeof(m), reference);
    CHECK(derive_key(uid, i, key) && memcmp(key, reference, 16) == 0);
    if (i == 0) {
      memcpy(key_0, key, 16);
    } else {
      CHECK(memcmp(key, key_0, 16) != 0);
    }
  }

  begin_case("the NDEF message is a kult.cash/$/ URL and fits one frame");
  static const uint8_t url[] = {0x28, 0xD1, 0x01, 0x24, 0x55, 0x04, 'k', 'u', 'l',
                                't',  '.',  'c',  'a',  's',  'h',  '/', '$', '/'};
  card_info_t card = {.type = REGULAR};
  uint8_t ndef[NDEF_LENGTH];
  CHECK(build_ndef(&card, ndef));
  CHECK(NDEF_LENGTH == 42 && ndef[0] == 0 && memcmp(ndef + 1, url, sizeof(url)) == 0);
  CHECK(ndef[sizeof(url) + 1] == 'A' && ndef[NDEF_LENGTH - 1] == 'A');
  CHECK(5 + sizeof(NDEF_ACCESS) + NDEF_LENGTH + MAC_LENGTH + 1 <= 64);
}

/* ---- flows against the simulated tag ---- */

static void load_test_master_key(void) {
  for (int i = 0; i < 16; i++) {
    master_key[i] = (uint8_t)(0x40 + i);
  }
  master_key_loaded = true;
}

// The NDEF file holds the card image header and a payload of only `payload`.
static bool tag_holds(char payload) {
  for (int i = 0; i < PAYLOAD_BASE64_LENGTH; i++) {
    if (tag.ndef[NDEF_PAYLOAD_OFFSET + i] != payload) {
      return false;
    }
  }
  return memcmp(tag.ndef, NDEF_HEADER, sizeof(NDEF_HEADER)) == 0;
}

static void test_flows(void) {
  load_test_master_key();
  byte_array_t uid = {.length = 7};
  card_info_t target = {.type = REGULAR, .chip = CHIP_NTAG424};
  uint8_t expected[NDEF_LENGTH];

  begin_case("a blank tag reads as uninitialized");
  blank_tag();
  memcpy(uid.bytes, tag.uid, 7);
  memcpy(target.id, tag.uid, 7);
  memset(&current_card, 0, sizeof(current_card));
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_UNINITIALIZED);
  CHECK(current_card.chip == CHIP_NTAG424 && memcmp(current_card.id, tag.uid, 7) == 0);

  begin_case("init derives all keys and locks the NDEF file");
  CHECK(ntag424_initialize_card(&target, true));
  CHECK(all_keys_derived());
  CHECK(tag.file_option == 0x01 && tag.rights[0] == 0x10 && tag.rights[1] == 0xE0);
  CHECK(build_ndef(&target, expected) && memcmp(tag.ndef, expected, NDEF_LENGTH) == 0);

  begin_case("our tag reads with Key 1 and goes through parse_card, without GetVersion");
  new_tap();
  parse_calls = 0;
  exchanges = 0;
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_OK && parse_calls == 1);
  CHECK(exchanges == 5);  // SELECT, GetKeyVersion, auth (2), ReadData
  CHECK(current_card.raw_payload_valid && memcmp(parsed_image, "/$$/AAAA", 8) == 0);
  CHECK(memcmp(current_card.raw_payload, parsed_image, CARD_IMAGE_LENGTH) == 0);

  begin_case("phones read the NDEF file without authentication, but cannot write it");
  tag.authenticated_key = -1;
  CHECK(file_access(false) == 0 && file_access(true) < 0);

  begin_case("re-init reuses the read's session and rewrites only the image");
  new_tap();
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_OK);
  exchanges = 0;
  payload_char = 'B';
  CHECK(ntag424_initialize_card(&target, false) && exchanges == 1);
  CHECK(tag_holds('B') && all_keys_derived());
  payload_char = 'A';

  begin_case("init interrupted at key 3 resumes on the next tap");
  blank_tag();
  tag.leave_at_change_key = 3;
  CHECK(!ntag424_initialize_card(&target, true));
  CHECK(tag.versions[0] == 0 && tag.versions[1] == 1 && tag.versions[2] == 1 &&
        tag.versions[3] == 0);
  tag.leave_at_change_key = -1;
  new_tap();
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_UNINITIALIZED);
  CHECK(ntag424_initialize_card(&target, true) && all_keys_derived());

  begin_case("init interrupted at Key 0, the last step, resumes");
  blank_tag();
  tag.leave_at_change_key = 0;
  CHECK(!ntag424_initialize_card(&target, true));
  tag.leave_at_change_key = -1;
  new_tap();
  CHECK(ntag424_initialize_card(&target, true) && all_keys_derived());

  begin_case("a 424 with our key version but other keys is invalid");
  blank_tag();
  for (int i = 0; i < KEY_COUNT; i++) {
    memset(tag.keys[i], 0x99, 16);
    tag.versions[i] = KEY_VERSION;
  }
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_INVALID);

  begin_case("an unknown key version is invalid, without authenticating");
  tag.versions[0] = 0x07;
  tag.pending = 0;
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_INVALID);
  CHECK(tag.pending != 10 && tag.authenticated_key < 0);

  begin_case("init refuses a tag with another UID before changing anything");
  blank_tag();
  tag.uid[6] ^= 0xFF;
  CHECK(!ntag424_initialize_card(&target, true) && tag.versions[1] == 0);
  CHECK(tag.file_option == 0 && tag.rights[1] == 0xEE);

  begin_case("crew targets are refused before any exchange");
  blank_tag();
  card_info_t crew = target;
  crew.type = CREW;
  CHECK(!ntag424_initialize_card(&crew, true) && tag.versions[1] == 0);

  begin_case("without a master key, 424 tags read as invalid and are not initialized");
  blank_tag();
  master_key_loaded = false;
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_INVALID);
  CHECK(!ntag424_initialize_card(&target, true) && tag.versions[0] == 0);
  master_key_loaded = true;

  begin_case("a blank card that isn't a 424 is not readable, so init can't target it");
  blank_tag();
  tag.other_chip = true;
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_NOT_READABLE);
  CHECK(!ntag424_initialize_card(&target, true) && tag.versions[1] == 0);

  begin_case("a target that is not a 424 (no answer) is not readable");
  blank_tag();
  tag.present = false;
  CHECK(ntag424_read_card(&uid, &current_card) == CARD_DETECTED_NOT_READABLE);
}

/* ---- payments against the simulated tag ---- */

static byte_array_t payment_uid;

// A fresh tag initialized with image 'A', then presented (new tap) and read:
// the read's result is the payment baseline.
static card_info_t present_initialized_tag(void) {
  card_info_t initial = {.type = REGULAR, .chip = CHIP_NTAG424};
  blank_tag();
  memcpy(initial.id, tag.uid, 7);
  payment_uid.length = 7;
  memcpy(payment_uid.bytes, tag.uid, 7);
  payload_char = 'A';
  CHECK(ntag424_initialize_card(&initial, true));
  new_tap();
  card_info_t baseline = {0};
  CHECK(ntag424_read_card(&payment_uid, &baseline) == CARD_DETECTED_OK);
  CHECK(baseline.raw_payload_valid && baseline.raw_payload[4] == 'A');
  return baseline;
}

static void test_payments(void) {
  load_test_master_key();
  card_info_t baseline, target, verified;

  begin_case("a payment reuses the read's session: one write, and the verify read sends nothing");
  baseline = present_initialized_tag();
  target = baseline;
  payload_char = 'B';
  exchanges = 0;
  tag.writes = 0;
  CHECK(ntag424_write_card(&target, &baseline));
  CHECK(exchanges == 1 && tag.writes == 1 && tag_holds('B'));
  parse_calls = 0;
  CHECK(ntag424_read_card(&payment_uid, &verified) == CARD_DETECTED_OK);
  CHECK(exchanges == 1 && parse_calls == 1 && verified.raw_payload[4] == 'B');

  begin_case("a lost write response: the retry finds the target and doesn't write again");
  baseline = present_initialized_tag();
  target = baseline;
  payload_char = 'B';
  tag.writes = 0;
  tag.lose_write_response = true;
  CHECK(!ntag424_write_card(&target, &baseline));
  CHECK(tag.writes == 1 && tag_holds('B'));
  CHECK(ntag424_write_card(&target, &baseline));  // same tap: a new session
  CHECK(tag.writes == 1);
  CHECK(ntag424_read_card(&payment_uid, &verified) == CARD_DETECTED_OK);
  CHECK(verified.raw_payload[4] == 'B');

  begin_case("contents changed since the baseline are not overwritten");
  baseline = present_initialized_tag();
  memset(tag.ndef + NDEF_PAYLOAD_OFFSET, 'C', PAYLOAD_BASE64_LENGTH);  // another terminal
  new_tap();  // re-presented after a failed attempt
  CHECK(ntag424_read_card(&payment_uid, &verified) == CARD_DETECTED_OK);
  target = baseline;
  payload_char = 'B';
  tag.writes = 0;
  CHECK(!ntag424_write_card(&target, &baseline));
  CHECK(tag.writes == 0 && tag_holds('C'));

  begin_case("a session from an earlier tap is never reused");
  baseline = present_initialized_tag();
  new_tap();
  target = baseline;
  payload_char = 'B';
  exchanges = 0;
  CHECK(ntag424_write_card(&target, &baseline));
  CHECK(exchanges > 1 && tag_holds('B'));  // selected and authenticated again

  begin_case("the tag leaving before the write changes nothing; the next tap completes it");
  baseline = present_initialized_tag();
  target = baseline;
  payload_char = 'B';
  tag.present = false;
  CHECK(!ntag424_write_card(&target, &baseline));
  CHECK(tag_holds('A'));
  new_tap();
  CHECK(ntag424_read_card(&payment_uid, &verified) == CARD_DETECTED_OK);
  CHECK(ntag424_write_card(&target, &baseline) && tag_holds('B'));

  payload_char = 'A';
}

static void test_recognition(void) {
  static const uint8_t datasheet[] = {0x06, 0x77, 0x77, 0x71, 0x02, 0x80};
  static const uint8_t an12196[] = {0x06, 0x77, 0x77, 0x61, 0x02, 0x80};
  static const uint8_t phone[] = {0x05, 0x78, 0x80, 0x70, 0x02};

  begin_case("the datasheet's and AN12196's NTAG 424 ATS are recognized");
  memcpy(polled_ats, datasheet, sizeof(datasheet));
  polled_ats_length = sizeof(datasheet);
  CHECK(ntag424_recognized());
  memcpy(polled_ats, an12196, sizeof(an12196));
  CHECK(ntag424_recognized());

  begin_case("other ATS, or none, are not recognized");
  memcpy(polled_ats, phone, sizeof(phone));
  polled_ats_length = sizeof(phone);
  CHECK(!ntag424_recognized());
  polled_ats[0] = 0x06;
  polled_ats_length = 0;
  CHECK(!ntag424_recognized());
}

int main(void) {
  test_an12196_vectors();
  test_keys_and_layout();
  test_recognition();
  test_flows();
  test_payments();
  printf("NTAG 424 host regression tests passed: %u cases (production driver, AN12196 "
         "vectors, ASan/UBSan).\n",
         cases);
  return 0;
}
