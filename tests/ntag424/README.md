# NTAG 424 DNA host regression tests

Run from the repository root with Clang and a host mbedtls 3.x available
(`brew install mbedtls@3`, or point `MBEDTLS_PREFIX` at another install):

```sh
sh tests/ntag424/run.sh
```

The script compiles the actual `main/ntag424.c` with AddressSanitizer and
UndefinedBehaviorSanitizer and links it against real mbedtls AES and CMAC.
Stubs replace only NVS, logging, the random source and the PN532 exchange.
The ROM CRC-32 stub follows the documented `esp_rom_crc32_le` convention
(inverted on entry and exit). `parse_card()` and `regular_card_payload()` from
`rfid.c` are replaced by seams. The binary is built in a temporary directory
and removed afterward.

**NXP AN12196 Rev. 2.0 worked examples.** These replay exact C-APDUs and
R-APDUs from the application note:

- ISO SELECT and the three-part GetVersion, including the UID check.
- GetKeyVersion.
- AuthenticateEV2First with the factory key (Table 14). It checks TI, both
  session keys and the command counter, with RndA injected.
- An AUTHENTICATION_ERROR answer.
- CommMode.Full ChangeFileSettings with its response MAC (Table 18). A
  tampered response MAC must be rejected.
- A CommMode.MAC command with MAC'd response data (Table 7).
- ChangeKey of another key (Table 25) and of Key 0 (Table 26). The second
  case ends the session, so there is no response MAC.
- The ChangeKey CRC-32.

**Key derivation and NDEF layout.** `derive_key()` must equal a written-out
AN10922 AES-128 diversification for every key slot, and the slot keys must
differ. The NDEF message must carry the same bytes as the EV1 NDEF TLV, and
the MAC'd write must stay a 64-byte single-frame APDU.

**Simulated tag.** It enforces the datasheet's rules: access rights and
CommMode selection (§8.2.3.3), command and response MACs, encryption padding,
ChangeKey cryptograms with their CRC, and ending the session on errors and on
changing Key 0. The flow cases cover:

- A blank tag is detected, and init derives all five keys, sets version
  `0x01` and locks the NDEF file.
- The read goes through Key 1 and `parse_card()`.
- Unauthenticated reads are allowed; unauthenticated writes are denied.
- Re-init rewrites only the image.
- Init interrupted at key 3 and at Key 0 resumes.
- Foreign keys are rejected, and so are unknown key versions, without an
  authentication attempt.
- A tag with another UID is refused before anything changes.
- Crew targets and a missing master key are refused.
- A target that isn't a 424 reads as not readable.

Payment cases use a per-tap PN532 activation counter (`new_tap()`):

- A payment reuses the read's session: exactly one WriteData, then one
  verify read.
- A write whose response is lost is not repeated: the retry opens a new
  session, finds the target and succeeds without writing.
- Contents that changed since the baseline are refused untouched.
- A session from an earlier tap is never reused.
- A tag that leaves before the write is unchanged, and the next tap
  completes the payment.

The simulated tag reuses the driver's own AES, CMAC and MAC helpers, which the
vector cases check independently. So it tests the flow logic, not
interoperability. RF timing, tag power and coupling, real EEPROM tearing and
the PN532 itself need hardware testing (see `docs/ntag424.md`).
