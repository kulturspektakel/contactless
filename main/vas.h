#ifndef VAS_H
#define VAS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Apple VAS (Wallet NFC pass) reader. The pass type ID is hard-coded in vas.c;
// the reader key comes from NVS. Runs on the RFID task, which owns the PN532.

// Loads the reader key from NVS (device_config/vas_key, 32-byte blob). Without
// a valid key, VAS stays disabled and the functions below do nothing.
void vas_load_key(void);

// Sends the VAS-only Enhanced Contactless Polling frame so iPhones in the
// field wake up and present the matching pass.
bool vas_send_ecp(void);

typedef enum {
  VAS_NOT_PRESENT,  // not an Apple VAS device; use the regular card flow
  VAS_RETRY,        // phone waits for authentication, or stopped answering; poll again
  VAS_DONE,         // read finished without a pass payload
  VAS_PASS_READ,    // pass payload decrypted into the caller's buffer
} vas_result_t;

#define VAS_PAYLOAD_SIZE 64

// Talks to the inlisted target if it is ISO-DEP: selects OSE.VAS.01, requests
// the pass and decrypts it. On VAS_PASS_READ, payload holds the pass message
// (without the VAS timestamp) and payload_length its length.
vas_result_t vas_read(uint8_t payload[VAS_PAYLOAD_SIZE], size_t* payload_length);

#endif
