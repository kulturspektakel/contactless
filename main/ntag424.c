#include "ntag424.h"
#include <esp_log.h>
#include <esp_random.h>
#include <string.h>
#include "constants.h"
#include "esp_rom_crc.h"
#include "mbedtls/aes.h"
#include "mbedtls/cipher.h"
#include "mbedtls/cmac.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include "pn532.h"

static const char* TAG = "ntag424";

#define KEY_LENGTH 16
#define KEY_COUNT 5
#define KEY_APP_MASTER 0  // init only: keys and file settings
#define KEY_CARD_DATA 1   // reads and writes the card image
#define KEY_VERSION 0x01  // factory keys are all zero, with version 0x00

#define FILE_NDEF 0x02
#define MAC_LENGTH 8
// One ISO-DEP frame (the card's FSC is 128 bytes, §8.1.1), so no chaining.
#define APDU_SIZE 120
#define RESPONSE_SIZE 120

#define CMD_AUTHENTICATE_EV2_FIRST 0x71
#define CMD_ADDITIONAL_FRAME 0xAF
#define CMD_CHANGE_FILE_SETTINGS 0x5F
#define CMD_CHANGE_KEY 0xC4
#define CMD_GET_KEY_VERSION 0x64
#define CMD_GET_VERSION 0x60
#define CMD_READ_DATA 0xAD
#define CMD_WRITE_DATA 0x8D

#define STATUS_OK 0x00
#define STATUS_ADDITIONAL_FRAME 0xAF
#define STATUS_AUTHENTICATION_ERROR 0xAE
#define STATUS_FAILED (-1)  // transport or protocol failure, no status from the card

// NLEN, then one URI record: "https://kult.cash/$/" and the payload. EV1
// cards carry the same payload under "/$$/"; the driver hands parse_card that
// card image, so only the NDEF file differs.
#define NDEF_PAYLOAD_OFFSET 19
#define NDEF_LENGTH (NDEF_PAYLOAD_OFFSET + PAYLOAD_BASE64_LENGTH)
static const uint8_t NDEF_HEADER[NDEF_PAYLOAD_OFFSET] = {
    // clang-format off
    0x00, NDEF_LENGTH - 2,              // NLEN
    0xD1, 0x01, NDEF_LENGTH - 6, 'U',   // short well-known URI record
    0x04,                               // "https://"
    'k', 'u', 'l', 't', '.', 'c', 'a', 's', 'h',
    '/', '$', '/',                      // regular 424 card prefix
    // clang-format on
};
// ReadData / WriteData header: file, offset, length (LSB first).
static const uint8_t NDEF_ACCESS[] = {FILE_NDEF, 0, 0, 0, NDEF_LENGTH, 0, 0};

// A single-frame write is tear-proof (§8.6): the card holds the old image or
// the new one, never a mix.
_Static_assert(5 + 7 + NDEF_LENGTH + MAC_LENGTH + 1 <= APDU_SIZE, "NDEF write must fit one frame");

// CommMode.MAC, then access rights coded ReadWrite|Change, Read|Write: anyone
// reads (phones), Key 1 reads and writes, Key 0 writes and changes settings.
// Because Key 1 satisfies ReadWrite, its reads are MAC'd too (§8.2.3.3).
static const uint8_t NDEF_FILE_SETTINGS[] = {
    0x01,
    (KEY_CARD_DATA << 4) | KEY_APP_MASTER,
    0xE0 | KEY_APP_MASTER
};

static const uint8_t FACTORY_KEY[KEY_LENGTH] = {0};
static const uint8_t ZERO_IV[16] = {0};

static uint8_t master_key[KEY_LENGTH];
static bool master_key_loaded = false;

typedef struct {
  uint8_t enc_key[KEY_LENGTH];
  uint8_t mac_key[KEY_LENGTH];
  uint8_t ti[4];
  uint16_t counter;
} session_t;

void ntag424_load_key(void) {
  nvs_handle_t nvs_handle;
  size_t size = sizeof(master_key);
  esp_err_t err = nvs_open(NVS_DEVICE_CONFIG, NVS_READONLY, &nvs_handle);
  if (err == ESP_OK) {
    err = nvs_get_blob(nvs_handle, NVS_NTAG424_KEY, master_key, &size);
    nvs_close(nvs_handle);
  }
  if (err == ESP_OK && size == sizeof(master_key)) {
    master_key_loaded = true;
    ESP_LOGI(TAG, "Master key loaded");
    return;
  }
  ESP_LOGW(TAG, "No master key in NVS (%s), NTAG 424 cards disabled", esp_err_to_name(err));
  mbedtls_platform_zeroize(master_key, sizeof(master_key));
}

static bool cmac(
    const uint8_t key[KEY_LENGTH],
    const uint8_t* input,
    size_t length,
    uint8_t output[16]
) {
  return mbedtls_cipher_cmac(
             mbedtls_cipher_info_from_type(MBEDTLS_CIPHER_AES_128_ECB),
             key,
             KEY_LENGTH * 8,
             input,
             length,
             output
         ) == 0;
}

static bool aes_cbc(
    int mode,
    const uint8_t key[KEY_LENGTH],
    const uint8_t iv[16],
    const uint8_t* input,
    size_t length,
    uint8_t* output
) {
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  uint8_t chain[16];
  memcpy(chain, iv, sizeof(chain));
  int ret = mode == MBEDTLS_AES_ENCRYPT ? mbedtls_aes_setkey_enc(&aes, key, KEY_LENGTH * 8)
                                        : mbedtls_aes_setkey_dec(&aes, key, KEY_LENGTH * 8);
  if (ret == 0) {
    ret = mbedtls_aes_crypt_cbc(&aes, mode, length, chain, input, output);
  }
  mbedtls_aes_free(&aes);
  return ret == 0;
}

#define DIVERSIFICATION_LABEL "kult.cash"
#define DIVERSIFICATION_INPUT_LENGTH (1 + LENGTH_ID + 1 + sizeof(DIVERSIFICATION_LABEL) - 1)
_Static_assert(
    DIVERSIFICATION_INPUT_LENGTH > 16 && DIVERSIFICATION_INPUT_LENGTH < 32,
    "AN10922 padding equals plain CMAC padding only for 17 to 31 input bytes"
);

// AN10922 AES-128 key diversification by UID and key slot:
// CMAC(master, 01h || UID || KeyNo || "kult.cash").
static bool derive_key(const uint8_t uid[LENGTH_ID], uint8_t key_no, uint8_t key[KEY_LENGTH]) {
  uint8_t input[DIVERSIFICATION_INPUT_LENGTH] = {0x01};
  memcpy(input + 1, uid, LENGTH_ID);
  input[1 + LENGTH_ID] = key_no;
  memcpy(input + 2 + LENGTH_ID, DIVERSIFICATION_LABEL, sizeof(DIVERSIFICATION_LABEL) - 1);
  return cmac(master_key, input, sizeof(input), key);
}

// Sends a native command (CLA 90h). Returns the card's status (SW2; SW1 is
// 91h) or STATUS_FAILED.
static int transceive(
    uint8_t cmd,
    const uint8_t* data,
    size_t length,
    uint8_t* response,
    size_t* response_length
) {
  uint8_t apdu[APDU_SIZE];
  if (length + 6 > sizeof(apdu)) {
    return STATUS_FAILED;
  }
  size_t apdu_length = 0;
  apdu[apdu_length++] = 0x90;
  apdu[apdu_length++] = cmd;
  apdu[apdu_length++] = 0x00;
  apdu[apdu_length++] = 0x00;
  if (length > 0) {
    apdu[apdu_length++] = length;
    memcpy(apdu + apdu_length, data, length);
    apdu_length += length;
  }
  apdu[apdu_length++] = 0x00;  // Le

  uint8_t buffer[RESPONSE_SIZE + 2];
  uint16_t buffer_length = sizeof(buffer);
  if (!iso14443a_in_data_exchange(apdu, apdu_length, buffer, &buffer_length) || buffer_length < 2) {
    ESP_LOGE(TAG, "Command %02X: no response", cmd);
    return STATUS_FAILED;
  }
  if (buffer[buffer_length - 2] != 0x91 || buffer_length - 2 > *response_length) {
    ESP_LOGE(
        TAG,
        "Command %02X: unexpected response (SW %02X%02X, %u bytes)",
        cmd,
        buffer[buffer_length - 2],
        buffer[buffer_length - 1],
        (unsigned)buffer_length
    );
    return STATUS_FAILED;
  }
  *response_length = buffer_length - 2;
  if (*response_length > 0) {
    memcpy(response, buffer, *response_length);
  }
  return buffer[buffer_length - 1];
}

static bool select_ndef_application(void) {
  static const uint8_t SELECT[] = {
      0x00, 0xA4, 0x04, 0x0C, 0x07, 0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01, 0x00
  };
  uint8_t response[2];
  uint16_t length = sizeof(response);
  if (!iso14443a_in_data_exchange(SELECT, sizeof(SELECT), response, &length) || length != 2) {
    ESP_LOGI(TAG, "SELECT NDEF application: no response");
    return false;
  }
  if (response[0] != 0x90 || response[1] != 0x00) {
    ESP_LOGI(TAG, "No NDEF application (SW %02X%02X)", response[0], response[1]);
    return false;
  }
  return true;
}

// GetVersion (§10.5.2). True for an NTAG 424 DNA (incl. TagTamper); uid
// receives the UID from the last part.
static bool read_version(uint8_t uid[LENGTH_ID]) {
  uint8_t part[16];
  size_t length = sizeof(part);
  if (transceive(CMD_GET_VERSION, NULL, 0, part, &length) != STATUS_ADDITIONAL_FRAME ||
      length != 7) {
    return false;
  }
  // NXP, NTAG, HW 3.x, 256 B storage, ISO/IEC 14443-4
  bool is_ntag424 =
      part[0] == 0x04 && part[1] == 0x04 && part[3] == 0x30 && part[5] == 0x11 && part[6] == 0x05;
  if (!is_ntag424) {
    ESP_LOGI(TAG, "Not an NTAG 424 DNA, hardware version:");
    ESP_LOG_BUFFER_HEX(TAG, part, length);
  }
  length = sizeof(part);
  if (transceive(CMD_ADDITIONAL_FRAME, NULL, 0, part, &length) != STATUS_ADDITIONAL_FRAME) {
    return false;
  }
  length = sizeof(part);
  if (transceive(CMD_ADDITIONAL_FRAME, NULL, 0, part, &length) != STATUS_OK || length != 14) {
    return false;
  }
  memcpy(uid, part, LENGTH_ID);
  return is_ntag424;
}

// GetKeyVersion without authentication. Returns the version or STATUS_FAILED.
static int key_version(uint8_t key_no) {
  uint8_t version;
  size_t length = sizeof(version);
  if (transceive(CMD_GET_KEY_VERSION, &key_no, 1, &version, &length) != STATUS_OK || length != 1) {
    return STATUS_FAILED;
  }
  return version;
}

// AuthenticateEV2First (§9.1.5, §9.1.7). Returns STATUS_OK, the card's error
// status (AUTHENTICATION_ERROR: the card has a different key) or
// STATUS_FAILED. Every failed attempt counts towards the key's lockout.
static int authenticate(session_t* session, uint8_t key_no, const uint8_t key[KEY_LENGTH]) {
  static const uint8_t SV_HEADER[] = {0xA5, 0x5A, 0x00, 0x01, 0x00, 0x80};
  uint8_t command[2] = {key_no, 0x00};  // no PCDcap2
  uint8_t response[32], rnd_a[16], rnd_b[16], message[32], sv[32];
  size_t length = sizeof(response);

  int status = transceive(CMD_AUTHENTICATE_EV2_FIRST, command, sizeof(command), response, &length);
  if (status != STATUS_ADDITIONAL_FRAME) {
    status = status == STATUS_OK ? STATUS_FAILED : status;
    goto out;
  }
  status = STATUS_FAILED;
  if (length != 16 || !aes_cbc(MBEDTLS_AES_DECRYPT, key, ZERO_IV, response, 16, rnd_b)) {
    goto out;
  }
  esp_fill_random(rnd_a, sizeof(rnd_a));
  memcpy(message, rnd_a, 16);
  memcpy(message + 16, rnd_b + 1, 15);  // RndB rotated left by one byte
  message[31] = rnd_b[0];
  if (!aes_cbc(MBEDTLS_AES_ENCRYPT, key, ZERO_IV, message, sizeof(message), message)) {
    goto out;
  }

  length = sizeof(response);
  status = transceive(CMD_ADDITIONAL_FRAME, message, sizeof(message), response, &length);
  if (status != STATUS_OK) {
    status = status == STATUS_ADDITIONAL_FRAME ? STATUS_FAILED : status;
    goto out;
  }
  status = STATUS_FAILED;
  // TI || RndA rotated left || PDcap2 || PCDcap2
  if (length != 32 ||
      !aes_cbc(MBEDTLS_AES_DECRYPT, key, ZERO_IV, response, sizeof(response), message) ||
      memcmp(message + 4, rnd_a + 1, 15) != 0 || message[19] != rnd_a[0]) {
    goto out;
  }

  memcpy(sv, SV_HEADER, sizeof(SV_HEADER));
  memcpy(sv + 6, rnd_a, 2);
  for (int i = 0; i < 6; i++) {
    sv[8 + i] = rnd_a[2 + i] ^ rnd_b[i];
  }
  memcpy(sv + 14, rnd_b + 6, 10);
  memcpy(sv + 24, rnd_a + 8, 8);
  if (!cmac(key, sv, sizeof(sv), session->enc_key)) {
    goto out;
  }
  sv[0] = 0x5A;
  sv[1] = 0xA5;
  if (!cmac(key, sv, sizeof(sv), session->mac_key)) {
    goto out;
  }
  memcpy(session->ti, message, sizeof(session->ti));
  session->counter = 0;
  status = STATUS_OK;

out:
  mbedtls_platform_zeroize(rnd_a, sizeof(rnd_a));
  mbedtls_platform_zeroize(rnd_b, sizeof(rnd_b));
  mbedtls_platform_zeroize(message, sizeof(message));
  mbedtls_platform_zeroize(sv, sizeof(sv));
  return status;
}

// CMAC over code || CmdCtr || TI || data, truncated to the 8 even-numbered
// bytes (§9.1.3, §9.1.9). code is the command, or 00h for a response.
static bool session_mac(
    const session_t* session,
    uint8_t code,
    const uint8_t* data,
    size_t length,
    uint8_t mac[MAC_LENGTH]
) {
  uint8_t input[7 + APDU_SIZE];
  if (length > APDU_SIZE) {
    return false;
  }
  input[0] = code;
  input[1] = session->counter & 0xFF;
  input[2] = session->counter >> 8;
  memcpy(input + 3, session->ti, sizeof(session->ti));
  memcpy(input + 7, data, length);
  uint8_t full[16];
  if (!cmac(session->mac_key, input, 7 + length, full)) {
    return false;
  }
  for (int i = 0; i < MAC_LENGTH; i++) {
    mac[i] = full[2 * i + 1];
  }
  return true;
}

// Sends a command under secure messaging (§9.1.9, §9.1.10): header in plain,
// data in plain (CommMode.MAC) or encrypted (CommMode.Full), and a MAC over
// both. Verifies the response MAC, unless the command ends the session
// (changing the authentication key), and copies exactly response_length
// bytes of plain response data. Any error ends the session on the card.
static bool secure_command(
    session_t* session,
    uint8_t cmd,
    const uint8_t* header,
    size_t header_length,
    const uint8_t* data,
    size_t data_length,
    bool encrypt,
    bool response_mac,
    uint8_t* response,
    size_t response_length
) {
  uint8_t body[APDU_SIZE];
  uint8_t plain[32] = {0};  // largest encrypted data: ChangeKey's 21 bytes, padded
  size_t padded_length = encrypt ? (data_length / 16 + 1) * 16 : data_length;
  size_t body_length = header_length + padded_length;
  if (body_length + MAC_LENGTH + 6 > APDU_SIZE || (encrypt && padded_length > sizeof(plain))) {
    return false;
  }
  memcpy(body, header, header_length);
  if (encrypt) {
    // Padding method 2; the IV is E(SesAuthENCKey, A55Ah || TI || CmdCtr || 0)
    uint8_t iv[16] = {0xA5, 0x5A};
    memcpy(plain, data, data_length);
    plain[data_length] = 0x80;
    memcpy(iv + 2, session->ti, sizeof(session->ti));
    iv[6] = session->counter & 0xFF;
    iv[7] = session->counter >> 8;
    bool ok =
        aes_cbc(MBEDTLS_AES_ENCRYPT, session->enc_key, ZERO_IV, iv, sizeof(iv), iv) &&
        aes_cbc(
            MBEDTLS_AES_ENCRYPT, session->enc_key, iv, plain, padded_length, body + header_length
        );
    mbedtls_platform_zeroize(plain, sizeof(plain));
    if (!ok) {
      return false;
    }
  } else if (data_length > 0) {
    memcpy(body + header_length, data, data_length);
  }
  if (!session_mac(session, cmd, body, body_length, body + body_length)) {
    return false;
  }

  uint8_t buffer[RESPONSE_SIZE];
  size_t length = sizeof(buffer);
  int status = transceive(cmd, body, body_length + MAC_LENGTH, buffer, &length);
  if (status != STATUS_OK) {
    ESP_LOGE(TAG, "Command %02X failed (status %d)", cmd, status);
    return false;
  }
  session->counter++;
  if (!response_mac) {
    return length == 0 && response_length == 0;
  }

  if (length != response_length + MAC_LENGTH) {
    return false;
  }
  uint8_t mac[MAC_LENGTH];
  if (!session_mac(session, STATUS_OK, buffer, response_length, mac) ||
      mbedtls_ct_memcmp(mac, buffer + response_length, MAC_LENGTH) != 0) {
    ESP_LOGE(TAG, "Response MAC mismatch for command %02X", cmd);
    return false;
  }
  if (response_length > 0) {
    memcpy(response, buffer, response_length);
  }
  return true;
}

static bool read_ndef(session_t* session, uint8_t ndef[NDEF_LENGTH]) {
  return secure_command(
      session,
      CMD_READ_DATA,
      NDEF_ACCESS,
      sizeof(NDEF_ACCESS),
      NULL,
      0,
      false,
      true,
      ndef,
      NDEF_LENGTH
  );
}

static bool write_ndef(session_t* session, const uint8_t ndef[NDEF_LENGTH]) {
  return secure_command(
      session,
      CMD_WRITE_DATA,
      NDEF_ACCESS,
      sizeof(NDEF_ACCESS),
      ndef,
      NDEF_LENGTH,
      false,
      true,
      NULL,
      0
  );
}

static bool change_ndef_file_settings(session_t* session) {
  uint8_t file = FILE_NDEF;
  return secure_command(
      session,
      CMD_CHANGE_FILE_SETTINGS,
      &file,
      1,
      NDEF_FILE_SETTINGS,
      sizeof(NDEF_FILE_SETTINGS),
      true,
      true,
      NULL,
      0
  );
}

// ChangeKey (§10.6.1) of a factory key, while authenticated with Key 0. The
// old key is all zero, so NewKey XOR OldKey is NewKey. Changing Key 0 itself
// ends the session.
static bool change_key(session_t* session, uint8_t key_no, const uint8_t new_key[KEY_LENGTH]) {
  uint8_t data[KEY_LENGTH + 5];
  memcpy(data, new_key, KEY_LENGTH);
  data[KEY_LENGTH] = KEY_VERSION;
  size_t data_length = KEY_LENGTH + 1;
  if (key_no != KEY_APP_MASTER) {
    // CRC32 of the new key: IEEE 802.3 without the final inversion
    uint32_t crc = ~esp_rom_crc32_le(0, new_key, KEY_LENGTH);
    for (int i = 0; i < 4; i++) {
      data[data_length++] = crc >> (8 * i);
    }
  }
  bool ok = secure_command(
      session,
      CMD_CHANGE_KEY,
      &key_no,
      1,
      data,
      data_length,
      true,
      key_no != KEY_APP_MASTER,
      NULL,
      0
  );
  mbedtls_platform_zeroize(data, sizeof(data));
  return ok;
}

// Checks via GetVersion that the selected card is an NTAG 424 DNA with the
// given UID.
static bool confirm_card(const uint8_t uid[LENGTH_ID]) {
  uint8_t version_uid[LENGTH_ID];
  if (!read_version(version_uid)) {
    return false;
  }
  if (memcmp(version_uid, uid, LENGTH_ID) != 0) {
    ESP_LOGE(TAG, "UID from GetVersion differs from the polled UID:");
    ESP_LOG_BUFFER_HEX(TAG, version_uid, LENGTH_ID);
    return false;
  }
  return true;
}

bool ntag424_recognized(void) {
  // §8.1.1 Table 4. TB(1) at index 3 (frame waiting times) isn't compared:
  // NXP's AN12196 example tag answers 61h instead of the datasheet's 71h.
  static const uint8_t ATS[] = {0x06, 0x77, 0x77, 0x71, 0x02, 0x80};
  const uint8_t* ats;
  return iso14443a_last_ats(&ats) == sizeof(ATS) && memcmp(ats, ATS, 3) == 0 &&
         memcmp(ats + 4, ATS + 4, 2) == 0;
}

static int authenticate_derived(session_t* session, const uint8_t uid[LENGTH_ID], uint8_t key_no) {
  uint8_t key[KEY_LENGTH];
  int status = derive_key(uid, key_no, key) ? authenticate(session, key_no, key) : STATUS_FAILED;
  mbedtls_platform_zeroize(key, sizeof(key));
  return status;
}

// The Key 1 session of the current PN532 activation. The read before a
// payment opens it; the write and the verify read reuse it, without selecting
// the card again. ndef is the NDEF file as last read or written in this
// session: nothing else can change it while the session is open.
static struct {
  bool open;
  uint32_t activation;
  uint8_t uid[LENGTH_ID];
  session_t session;
  uint8_t ndef[NDEF_LENGTH];
} card_session;

static void end_card_session(void) {
  mbedtls_platform_zeroize(&card_session, sizeof(card_session));
}

static bool card_session_open(const uint8_t uid[LENGTH_ID]) {
  return card_session.open && card_session.activation == iso14443a_activation_id() &&
         memcmp(card_session.uid, uid, LENGTH_ID) == 0;
}

// Selects the card and opens a new Key 1 session, which reads the NDEF file.
// Returns CARD_DETECTED_OK, or the card event saying why not. For one of our
// cards, authenticating with the UID-derived Key 1 proves both the chip and
// the UID, so only a blank card needs GetVersion.
static event_t open_card_session(const uint8_t uid[LENGTH_ID]) {
  end_card_session();
  if (!select_ndef_application()) {
    return CARD_DETECTED_NOT_READABLE;  // not an NTAG 424 DNA, e.g. a phone
  }
  if (!master_key_loaded) {
    ESP_LOGE(TAG, "NTAG 424 card, but no master key");
    return CARD_DETECTED_INVALID;
  }
  // Never probe keys by authenticating: a locked Key 0 can't be recovered
  // (§9). The key version tells blank cards (0x00) from ours.
  int version = key_version(KEY_APP_MASTER);
  if (version == STATUS_FAILED) {
    return CARD_DETECTED_NOT_READABLE;
  }
  if (version == 0x00) {
    if (!confirm_card(uid)) {
      return CARD_DETECTED_NOT_READABLE;
    }
    // Init changes Key 0 last, so an interrupted init reads as blank again.
    ESP_LOGI(TAG, "Card is blank");
    return CARD_DETECTED_UNINITIALIZED;
  }
  if (version != KEY_VERSION) {
    ESP_LOGE(TAG, "Not one of our cards (key version %d)", version);
    return CARD_DETECTED_INVALID;
  }
  int status = authenticate_derived(&card_session.session, uid, KEY_CARD_DATA);
  if (status == STATUS_OK && read_ndef(&card_session.session, card_session.ndef)) {
    card_session.open = true;
    card_session.activation = iso14443a_activation_id();
    memcpy(card_session.uid, uid, LENGTH_ID);
    return CARD_DETECTED_OK;
  }
  end_card_session();
  ESP_LOGE(TAG, "Opening card session failed (auth status %d)", status);
  return status == STATUS_AUTHENTICATION_ERROR ? CARD_DETECTED_INVALID
                                               : CARD_DETECTED_NOT_READABLE;
}

// Reuses this activation's card session, or opens a new one, e.g. on a retry
// after an error ended it.
static bool ensure_card_session(const uint8_t uid[LENGTH_ID]) {
  return card_session_open(uid) || open_card_session(uid) == CARD_DETECTED_OK;
}

// Any card error ends the session on the card, so it ends here too.
static bool read_card_session(void) {
  if (!read_ndef(&card_session.session, card_session.ndef)) {
    end_card_session();
    return false;
  }
  return true;
}

static bool write_card_session(const uint8_t ndef[NDEF_LENGTH]) {
  if (!write_ndef(&card_session.session, ndef)) {
    end_card_session();
    return false;
  }
  memcpy(card_session.ndef, ndef, NDEF_LENGTH);
  return true;
}

// The card image (the EV1 prefix "/$$/" and the payload) of an NDEF file
// holding a regular card.
static bool ndef_image(const uint8_t ndef[NDEF_LENGTH], uint8_t image[CARD_IMAGE_LENGTH]) {
  if (memcmp(ndef, NDEF_HEADER, sizeof(NDEF_HEADER)) != 0) {
    return false;
  }
  memset(image, 0, CARD_IMAGE_LENGTH);
  memcpy(image, "/$$/", 4);
  memcpy(image + 4, ndef + NDEF_PAYLOAD_OFFSET, PAYLOAD_BASE64_LENGTH);
  return true;
}

event_t ntag424_read_card(byte_array_t* uid, card_info_t* card) {
  card_info_t new_card = {.chip = CHIP_NTAG424};
  memcpy(new_card.id, uid->bytes, LENGTH_ID);

  if (card_session_open(uid->bytes)) {
    // The verify read after a write in this activation: one MAC'd read.
    if (!read_card_session()) {
      return CARD_DETECTED_NOT_READABLE;
    }
  } else {
    event_t event = open_card_session(uid->bytes);
    if (event == CARD_DETECTED_UNINITIALIZED) {
      *card = new_card;
    }
    if (event != CARD_DETECTED_OK) {
      return event;
    }
  }

  uint8_t image[CARD_IMAGE_LENGTH];
  if (!ndef_image(card_session.ndef, image)) {
    ESP_LOGE(TAG, "NDEF file doesn't hold a regular card image");
    return CARD_DETECTED_INVALID;
  }
  memcpy(new_card.raw_payload, image, sizeof(image));
  new_card.raw_payload_valid = true;
  return parse_card(image, new_card, NULL, card);  // no hardware counter
}

static bool build_ndef(card_info_t* card, uint8_t ndef[NDEF_LENGTH]) {
  uint8_t payload[PAYLOAD_BASE64_LENGTH + 2];
  if (!regular_card_payload(card, payload)) {
    return false;
  }
  memcpy(ndef, NDEF_HEADER, sizeof(NDEF_HEADER));
  memcpy(ndef + NDEF_PAYLOAD_OFFSET, payload, PAYLOAD_BASE64_LENGTH);
  return true;
}

bool ntag424_write_card(card_info_t* card, const card_info_t* baseline) {
  if (card->type != REGULAR) {
    ESP_LOGE(TAG, "NTAG 424 cards are regular cards only");
    return false;
  }
  uint8_t target[NDEF_LENGTH];
  if (!build_ndef(card, target)) {
    ESP_LOGE(TAG, "Creating payload failed");
    return false;
  }
  if (!ensure_card_session(card->id)) {
    return false;
  }
  // A single-frame write leaves the old image or the new one (§8.6), so these
  // are the only two states an interrupted attempt can leave behind.
  if (memcmp(card_session.ndef, target, NDEF_LENGTH) == 0) {
    ESP_LOGI(TAG, "Card already holds the pending image");  // a lost response
    return true;
  }
  // baseline->raw_payload is the card image ntag424_read_card built.
  uint8_t image[CARD_IMAGE_LENGTH];
  if (!ndef_image(card_session.ndef, image) ||
      memcmp(image, baseline->raw_payload, CARD_IMAGE_LENGTH) != 0) {
    ESP_LOGE(TAG, "Card contents conflict with pending transaction");
    return false;
  }
  return write_card_session(target);
}

// Blank card to ours. Resumable: Key 0 changes last, and the other keys'
// versions show which of them an interrupted init already changed.
static bool personalize(const uint8_t uid[LENGTH_ID], const uint8_t ndef[NDEF_LENGTH]) {
  int versions[KEY_COUNT];
  for (int i = 0; i < KEY_COUNT; i++) {
    versions[i] = key_version(i);
    if (versions[i] == STATUS_FAILED) {
      return false;
    }
  }
  if (versions[KEY_APP_MASTER] != 0x00) {
    ESP_LOGE(TAG, "Card is no longer blank");
    return false;
  }

  session_t session;
  int status = authenticate(&session, KEY_APP_MASTER, FACTORY_KEY);
  // The settings switch the file to CommMode.MAC, so the write is MAC'd.
  bool ok =
      status == STATUS_OK && change_ndef_file_settings(&session) && write_ndef(&session, ndef);
  if (!ok) {
    ESP_LOGE(TAG, "Writing NDEF file and settings failed (auth status %d)", status);
  }

  uint8_t key[KEY_LENGTH];
  for (int i = KEY_APP_MASTER + 1; ok && i < KEY_COUNT; i++) {
    if (versions[i] == KEY_VERSION) {
      continue;
    }
    ok = versions[i] == 0x00 && derive_key(uid, i, key) && change_key(&session, i, key);
    if (!ok) {
      ESP_LOGE(TAG, "Changing key %d failed (version %d)", i, versions[i]);
    }
  }
  if (ok) {
    ok = derive_key(uid, KEY_APP_MASTER, key) && change_key(&session, KEY_APP_MASTER, key);
    if (!ok) {
      ESP_LOGE(TAG, "Changing key 0 failed");
    }
  }
  mbedtls_platform_zeroize(key, sizeof(key));
  mbedtls_platform_zeroize(&session, sizeof(session));
  return ok;
}

bool ntag424_initialize_card(card_info_t* card, bool is_uninitialized) {
  if (card->type != REGULAR) {
    ESP_LOGE(TAG, "NTAG 424 cards are regular cards only");
    return false;
  }
  if (!master_key_loaded) {
    ESP_LOGE(TAG, "No master key");
    return false;
  }
  uint8_t ndef[NDEF_LENGTH];
  if (!build_ndef(card, ndef)) {
    ESP_LOGE(TAG, "Creating payload failed");
    return false;
  }
  bool ok;
  if (is_uninitialized) {
    ok = select_ndef_application() && confirm_card(card->id) && personalize(card->id, ndef);
  } else {
    // One of our cards: rewrite its image with Key 1.
    ok = ensure_card_session(card->id) && write_card_session(ndef);
  }
  if (ok) {
    ESP_LOGI(TAG, "Card initialized successfully");
  }
  return ok;
}
