#include "vas.h"
#include <esp_log.h>
#include <esp_random.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "mbedtls/ecdh.h"
#include "mbedtls/esp_mbedtls_random.h"
#include "mbedtls/gcm.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"
#include "constants.h"
#include "nvs.h"
#include "pn532.h"

// Protocol reference: proxmark3 client/src/cmdhfvas.c.

#define TAG "vas"
#define VAS_RESPONSE_SIZE 256
#define VAS_KEY_ID_LENGTH 4
#define VAS_EPHEMERAL_X_LENGTH 32
#define VAS_GCM_TAG_LENGTH 16
#define VAS_TIMESTAMP_LENGTH 4
// VAS timestamps count seconds from 2001-01-01 (Apple's reference date).
#define VAS_EPOCH_OFFSET 978307200

static const char VAS_PASS_TYPE_ID[] = "pass.de.kulturspektakel.crew";

// Reader key (P-256 scalar) from NVS; the pass's nfc.encryptionPublicKey is
// its public half. Without it, VAS stays off.
static uint8_t vas_reader_private_key[32];
// First 4 bytes of SHA-256(public key X); the phone prefixes each cryptogram
// with the ID of the reader key it was encrypted for.
static uint8_t vas_key_id[VAS_KEY_ID_LENGTH];
static bool vas_enabled;

// VAS mode, sent in the ECP frame and the GET VAS DATA capabilities. VAS only:
// the terminal takes no payments. (VAS or Pay was tested and didn't change
// the iPhone's double click + Face ID prompt.)
#define VAS_MODE_VAS_OR_PAY 0x00
#define VAS_MODE_VAS_AND_PAY 0x01
#define VAS_MODE_VAS_ONLY 0x02
#define VAS_MODE VAS_MODE_VAS_ONLY

// 6A 01 00 00 <mode> + CRC_A over the first five bytes.
#if VAS_MODE == VAS_MODE_VAS_OR_PAY
#define VAS_ECP_CRC 0xF6, 0xF1
#elif VAS_MODE == VAS_MODE_VAS_AND_PAY
#define VAS_ECP_CRC 0x7F, 0xE0
#elif VAS_MODE == VAS_MODE_VAS_ONLY
#define VAS_ECP_CRC 0xE4, 0xD2
#else
#error "Unknown VAS_MODE"
#endif
static const uint8_t VAS_ECP_FRAME[] = {0x6A, 0x01, 0x00, 0x00, VAS_MODE, VAS_ECP_CRC};

static const uint8_t SELECT_OSE_VAS[] = {
    0x00, 0xA4, 0x04, 0x00, 0x0A, 'O', 'S', 'E', '.', 'V', 'A', 'S', '.', '0', '1', 0x00,
};

// GET VAS DATA: version 1.0, terminal nonce (filled per request), terminal
// capabilities (final request, VAS_MODE), SHA-256(VAS_PASS_TYPE_ID) -- update
// the hash together with the pass type ID.
#define GET_VAS_DATA_NONCE_OFFSET 13
#define GET_VAS_DATA_PID_HASH_OFFSET 27
static const uint8_t GET_VAS_DATA_TEMPLATE[] = {
    0x80, 0xCA, 0x01, 0x01, 0x36,              // CLA INS P1 P2(full request) Lc
    0x9F, 0x22, 0x02, 0x01, 0x00,              // version
    0x9F, 0x28, 0x04, 0, 0, 0, 0,              // terminal nonce
    0x9F, 0x26, 0x04, 0x00, 0x80, 0x00, VAS_MODE,  // terminal capabilities
    0x9F, 0x25, 0x20,                          // pass type ID hash
    0xe4, 0x07, 0xab, 0xac, 0xf7, 0x93, 0xc8, 0x9b, 0x2a, 0x06, 0x3e, 0xef, 0xbf, 0x8c, 0xcb, 0x1b,
    0x80, 0x91, 0xea, 0xd2, 0x00, 0x95, 0xa6, 0x43, 0x0e, 0x0b, 0x60, 0x69, 0x12, 0xe0, 0x6e, 0x55,
    0x00,  // Le
};
_Static_assert(sizeof(GET_VAS_DATA_TEMPLATE) == 5 + 0x36 + 1, "GET VAS DATA Lc");
#define VAS_PID_HASH (GET_VAS_DATA_TEMPLATE + GET_VAS_DATA_PID_HASH_OFFSET)

// X9.63 KDF shared info: length-prefixed algorithm ID and label, followed by
// the pass type ID hash. Older phones use the label alone.
static const uint8_t KDF_SHARED_INFO_PREFIX[] = "\x0D" "id-aes256-GCM" "ApplePay encrypted VAS data";
#define KDF_ALGORITHM_ID_LENGTH 14  // 0x0D + "id-aes256-GCM"
#define KDF_SHARED_INFO_PREFIX_LENGTH (sizeof(KDF_SHARED_INFO_PREFIX) - 1)

// Derives the key ID from the private key, so the two can't disagree.
static bool vas_derive_key_id(void) {
  mbedtls_ecp_group group;
  mbedtls_ecp_point public_key;
  mbedtls_mpi private_key;
  mbedtls_ecp_group_init(&group);
  mbedtls_ecp_point_init(&public_key);
  mbedtls_mpi_init(&private_key);

  uint8_t compressed[1 + 32];
  size_t compressed_length = 0;
  int ret = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1);
  if (ret == 0) {
    ret = mbedtls_mpi_read_binary(
        &private_key, vas_reader_private_key, sizeof(vas_reader_private_key)
    );
  }
  if (ret == 0) {
    ret = mbedtls_ecp_check_privkey(&group, &private_key);
  }
  if (ret == 0) {
    ret = mbedtls_ecp_mul(&group, &public_key, &private_key, &group.G, mbedtls_esp_random, NULL);
  }
  if (ret == 0) {
    ret = mbedtls_ecp_point_write_binary(
        &group,
        &public_key,
        MBEDTLS_ECP_PF_COMPRESSED,
        &compressed_length,
        compressed,
        sizeof(compressed)
    );
  }
  uint8_t hash[32];
  if (ret == 0) {
    ret = mbedtls_sha256(compressed + 1, 32, hash, 0);  // X without the sign byte
  }
  if (ret == 0) {
    memcpy(vas_key_id, hash, VAS_KEY_ID_LENGTH);
  }

  mbedtls_mpi_free(&private_key);
  mbedtls_ecp_point_free(&public_key);
  mbedtls_ecp_group_free(&group);
  return ret == 0;
}

void vas_load_key(void) {
  nvs_handle_t nvs_handle;
  size_t size = sizeof(vas_reader_private_key);
  esp_err_t err = nvs_open(NVS_DEVICE_CONFIG, NVS_READONLY, &nvs_handle);
  if (err == ESP_OK) {
    err = nvs_get_blob(nvs_handle, NVS_VAS_KEY, vas_reader_private_key, &size);
    nvs_close(nvs_handle);
  }
  if (err != ESP_OK || size != sizeof(vas_reader_private_key)) {
    ESP_LOGW(TAG, "No VAS reader key in NVS (%s), Wallet passes disabled", esp_err_to_name(err));
  } else if (!vas_derive_key_id()) {
    ESP_LOGE(TAG, "VAS reader key in NVS is not a valid P-256 key");
  } else {
    vas_enabled = true;
    ESP_LOGI(TAG, "VAS reader key loaded, key ID:");
    ESP_LOG_BUFFER_HEX(TAG, vas_key_id, VAS_KEY_ID_LENGTH);
    return;
  }
  mbedtls_platform_zeroize(vas_reader_private_key, sizeof(vas_reader_private_key));
}

bool vas_send_ecp(void) {
  return vas_enabled && iso14443a_send_raw_frame(VAS_ECP_FRAME, sizeof(VAS_ECP_FRAME));
}

// Finds tag among the direct BER-TLV children of data.
static bool tlv_find(
    const uint8_t* data,
    size_t length,
    uint16_t tag,
    const uint8_t** value,
    size_t* value_length
) {
  size_t i = 0;
  while (i < length) {
    uint16_t current = data[i++];
    if ((current & 0x1F) == 0x1F) {
      if (i >= length) {
        return false;
      }
      current = (uint16_t)(current << 8) | data[i++];
    }
    if (i >= length) {
      return false;
    }
    size_t current_length = data[i++];
    if (current_length == 0x81) {
      if (i >= length) {
        return false;
      }
      current_length = data[i++];
    } else if (current_length > 0x80) {
      return false;
    }
    if (current_length > length - i) {
      return false;
    }
    if (current == tag) {
      *value = data + i;
      *value_length = current_length;
      return true;
    }
    i += current_length;
  }
  return false;
}

// Returns the status word, or 0 if the exchange itself failed.
static uint16_t vas_transceive(
    const uint8_t* apdu,
    uint8_t apdu_length,
    uint8_t* response,
    uint16_t* response_length
) {
  uint16_t length = *response_length;
  if (!iso14443a_in_data_exchange(apdu, apdu_length, response, &length) || length < 2) {
    return 0;
  }
  *response_length = length - 2;
  return (uint16_t)(response[length - 2] << 8) | response[length - 1];
}

static bool vas_shared_secret(const uint8_t* ephemeral_x, uint8_t* shared_secret) {
  // The phone sends only X. Either Y root gives the same ECDH X coordinate.
  uint8_t compressed[1 + VAS_EPHEMERAL_X_LENGTH] = {0x02};
  memcpy(compressed + 1, ephemeral_x, VAS_EPHEMERAL_X_LENGTH);

  mbedtls_ecp_group group;
  mbedtls_ecp_point ephemeral;
  mbedtls_mpi private_key, shared;
  mbedtls_ecp_group_init(&group);
  mbedtls_ecp_point_init(&ephemeral);
  mbedtls_mpi_init(&private_key);
  mbedtls_mpi_init(&shared);

  int ret = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1);
  if (ret == 0) {
    ret = mbedtls_ecp_point_read_binary(&group, &ephemeral, compressed, sizeof(compressed));
  }
  if (ret == 0) {
    ret = mbedtls_mpi_read_binary(
        &private_key, vas_reader_private_key, sizeof(vas_reader_private_key)
    );
  }
  if (ret == 0) {
    ret = mbedtls_ecdh_compute_shared(
        &group, &shared, &ephemeral, &private_key, mbedtls_esp_random, NULL
    );
  }
  if (ret == 0) {
    ret = mbedtls_mpi_write_binary(&shared, shared_secret, 32);
  }

  mbedtls_mpi_free(&shared);
  mbedtls_mpi_free(&private_key);
  mbedtls_ecp_point_free(&ephemeral);
  mbedtls_ecp_group_free(&group);
  return ret == 0;
}

// ANSI X9.63 KDF (single SHA-256 block over Z || 00000001 || shared info)
// followed by AES-256-GCM with a 16-byte all-zero IV.
static bool vas_decrypt_with(
    const uint8_t* shared_secret,
    const uint8_t* shared_info,
    size_t shared_info_length,
    const uint8_t* aad,
    size_t aad_length,
    const uint8_t* cryptogram,
    size_t cryptogram_length,
    uint8_t* plaintext
) {
  static const uint8_t counter[4] = {0x00, 0x00, 0x00, 0x01};
  static const uint8_t iv[16] = {0};
  const size_t header_length = VAS_KEY_ID_LENGTH + VAS_EPHEMERAL_X_LENGTH;
  uint8_t kdf_input[32 + sizeof(counter) + KDF_SHARED_INFO_PREFIX_LENGTH + 32];
  uint8_t key[32];

  memcpy(kdf_input, shared_secret, 32);
  memcpy(kdf_input + 32, counter, sizeof(counter));
  memcpy(kdf_input + 32 + sizeof(counter), shared_info, shared_info_length);
  int ret = mbedtls_sha256(kdf_input, 32 + sizeof(counter) + shared_info_length, key, 0);
  mbedtls_platform_zeroize(kdf_input, sizeof(kdf_input));

  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  if (ret == 0) {
    ret = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, sizeof(key) * 8);
  }
  if (ret == 0) {
    ret = mbedtls_gcm_auth_decrypt(
        &gcm,
        cryptogram_length - header_length - VAS_GCM_TAG_LENGTH,
        iv,
        sizeof(iv),
        aad,
        aad_length,
        cryptogram + cryptogram_length - VAS_GCM_TAG_LENGTH,
        VAS_GCM_TAG_LENGTH,
        cryptogram + header_length,
        plaintext
    );
  }
  mbedtls_gcm_free(&gcm);
  mbedtls_platform_zeroize(key, sizeof(key));
  return ret == 0;
}

static bool vas_decrypt(
    const uint8_t* cryptogram,
    size_t cryptogram_length,
    uint8_t* plaintext,
    size_t* plaintext_length
) {
  const size_t header_length = VAS_KEY_ID_LENGTH + VAS_EPHEMERAL_X_LENGTH;
  if (cryptogram_length < header_length + VAS_TIMESTAMP_LENGTH + VAS_GCM_TAG_LENGTH) {
    ESP_LOGE(TAG, "Cryptogram too short (%u bytes)", (unsigned)cryptogram_length);
    return false;
  }
  if (memcmp(cryptogram, vas_key_id, VAS_KEY_ID_LENGTH) != 0) {
    ESP_LOGE(TAG, "Cryptogram is for a different reader key:");
    ESP_LOG_BUFFER_HEX(TAG, cryptogram, VAS_KEY_ID_LENGTH);
    return false;
  }

  uint8_t shared_secret[32];
  if (!vas_shared_secret(cryptogram + VAS_KEY_ID_LENGTH, shared_secret)) {
    ESP_LOGE(TAG, "ECDH with the mobile ephemeral key failed");
    return false;
  }

  uint8_t shared_info[KDF_SHARED_INFO_PREFIX_LENGTH + 32];
  memcpy(shared_info, KDF_SHARED_INFO_PREFIX, KDF_SHARED_INFO_PREFIX_LENGTH);
  memcpy(shared_info + KDF_SHARED_INFO_PREFIX_LENGTH, VAS_PID_HASH, 32);
  // Current phones: full shared info, no AAD. Older phones: the label alone as
  // shared info, the pass hash as AAD.
  bool ok = vas_decrypt_with(
                shared_secret,
                shared_info,
                sizeof(shared_info),
                NULL,
                0,
                cryptogram,
                cryptogram_length,
                plaintext
            ) ||
            vas_decrypt_with(
                shared_secret,
                KDF_SHARED_INFO_PREFIX + KDF_ALGORITHM_ID_LENGTH,
                KDF_SHARED_INFO_PREFIX_LENGTH - KDF_ALGORITHM_ID_LENGTH,
                VAS_PID_HASH,
                32,
                cryptogram,
                cryptogram_length,
                plaintext
            );
  mbedtls_platform_zeroize(shared_secret, sizeof(shared_secret));
  if (!ok) {
    ESP_LOGE(TAG, "Cryptogram authentication failed");
    return false;
  }
  *plaintext_length = cryptogram_length - header_length - VAS_GCM_TAG_LENGTH;
  return true;
}

vas_result_t vas_read(uint8_t payload[VAS_PAYLOAD_SIZE], size_t* payload_length) {
  if (!vas_enabled || (iso14443a_last_sak() & 0x20) == 0) {
    return VAS_NOT_PRESENT;  // no reader key, or not ISO-DEP
  }

  uint8_t response[VAS_RESPONSE_SIZE];
  uint16_t response_length = sizeof(response);
  uint16_t status_word =
      vas_transceive(SELECT_OSE_VAS, sizeof(SELECT_OSE_VAS), response, &response_length);
  if (status_word == 0) {
    // No answer at all: the phone moved away (it may come straight back).
    ESP_LOGW(TAG, "No answer to SELECT OSE.VAS.01, polling again");
    return VAS_RETRY;
  }
  if (status_word != 0x9000) {
    ESP_LOGI(TAG, "No OSE.VAS.01 applet (SW %04X)", status_word);
    return VAS_NOT_PRESENT;
  }

  const uint8_t *fci, *value;
  size_t fci_length, value_length;
  if (!tlv_find(response, response_length, 0x6F, &fci, &fci_length) ||
      !tlv_find(fci, fci_length, 0x9F21, &value, &value_length) || value_length != 2 ||
      value[0] != 0x01 || value[1] != 0x00) {
    ESP_LOGE(TAG, "Unsupported VAS version");
    return VAS_DONE;
  }
  if (!tlv_find(fci, fci_length, 0x9F23, &value, &value_length) || value_length != 4) {
    ESP_LOGE(TAG, "Missing mobile capabilities");
    return VAS_DONE;
  }
  uint8_t capabilities = value[3];
  ESP_LOGI(TAG, "OSE.VAS.01 selected, mobile capabilities 0x%02X", capabilities);
  if (value[0] != 0 || value[1] != 0 || value[2] != 0 || (capabilities & 0x08) == 0) {
    ESP_LOGW(TAG, "Phone does not allow VAS right now");
    return VAS_DONE;
  }

  uint8_t get_vas_data[sizeof(GET_VAS_DATA_TEMPLATE)];
  memcpy(get_vas_data, GET_VAS_DATA_TEMPLATE, sizeof(get_vas_data));
  esp_fill_random(get_vas_data + GET_VAS_DATA_NONCE_OFFSET, 4);

  response_length = sizeof(response);
  status_word = vas_transceive(get_vas_data, sizeof(get_vas_data), response, &response_length);
  if (status_word == 0) {
    ESP_LOGW(TAG, "No answer to GET VAS DATA, polling again");
    return VAS_RETRY;
  }
  if (status_word == 0x6287 || status_word == 0x6984) {
    // The phone now shows the pass for Face ID / confirmation (6287: locked,
    // 6984: user intervention); the next poll after that returns it.
    ESP_LOGI(TAG, "Waiting for authentication on the phone (SW %04X)", status_word);
    return VAS_RETRY;
  }
  if ((status_word >> 8) != 0x90 && (status_word >> 8) != 0x91) {
    // 6A83: pass not in Wallet or not the one on screen.
    ESP_LOGW(TAG, "GET VAS DATA failed (SW %04X)", status_word);
    return VAS_DONE;
  }

  const uint8_t *body, *cryptogram;
  size_t body_length, cryptogram_length;
  if (!tlv_find(response, response_length, 0x70, &body, &body_length) ||
      !tlv_find(body, body_length, 0x9F27, &cryptogram, &cryptogram_length)) {
    ESP_LOGE(TAG, "GET VAS DATA response has no cryptogram");
    ESP_LOG_BUFFER_HEX(TAG, response, response_length);
    return VAS_DONE;
  }

  uint8_t plaintext[VAS_RESPONSE_SIZE];
  size_t plaintext_length;
  if (!vas_decrypt(cryptogram, cryptogram_length, plaintext, &plaintext_length)) {
    ESP_LOG_BUFFER_HEX(TAG, cryptogram, cryptogram_length);
    return VAS_DONE;
  }

  uint32_t timestamp = ((uint32_t)plaintext[0] << 24) | ((uint32_t)plaintext[1] << 16) |
                       ((uint32_t)plaintext[2] << 8) | plaintext[3];
  time_t unix_time = (time_t)timestamp + VAS_EPOCH_OFFSET;
  struct tm tm;
  gmtime_r(&unix_time, &tm);
  char when[24];
  strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
  size_t message_length = plaintext_length - VAS_TIMESTAMP_LENGTH;
  // The message is the crew credential, so it isn't logged.
  ESP_LOGI(
      TAG, "Pass %s read, %u bytes (issued %s UTC)", VAS_PASS_TYPE_ID, (unsigned)message_length, when
  );
  if (message_length > VAS_PAYLOAD_SIZE) {
    ESP_LOGE(TAG, "Pass message too long (%u bytes)", (unsigned)message_length);
    return VAS_DONE;
  }
  memcpy(payload, plaintext + VAS_TIMESTAMP_LENGTH, message_length);
  *payload_length = message_length;
  return VAS_PASS_READ;
}
