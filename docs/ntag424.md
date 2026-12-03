# NTAG 424 DNA cards — status and next steps

New regular cards can be NTAG 424 DNA, next to the Ultralight EV1 cards.
Crew cards stay EV1 (or Wallet passes). The design rules (keys, access
rights, init order, what never to do) are in the "NTAG 424 DNA cards"
section of [`CLAUDE.md`](../CLAUDE.md); the driver is
[`main/ntag424.c`](../main/ntag424.c).

## Status (2026-11-29)

| Area | State |
| --- | --- |
| Detection (blank / ours / foreign / not a 424) | done, works on hardware |
| Init (blank → ours, resumable; re-init of ours) | done, completed on hardware once |
| Authenticated read (Key 1, MAC'd) + `parse_card` | done, works on hardware |
| Crew init ignores 424s | done, not yet checked on hardware |
| Payments (`WRITE_CARD`: charge, cash-out, repair) | done; top-up and charge worked on hardware, incl. completing after a lost write on re-presentation |

The payload in the NDEF file is byte-for-byte the EV1 format (23 chars,
salted SHA-1 signature), but under a one-dollar prefix:
`https://kult.cash/$/<23 chars>` (EV1: `/$$/`). No SUN/SDM.

## Hardware test findings

First test with small NTAG 424 **stickers** on a terminal with the usual
PN532 module:

- Lying in the middle of the reader, a sticker answers a few commands (SELECT,
  GetVersion, GetKeyVersion, even the AES authentication) and then goes
  silent after 0.3–1 s: PN532 status `0x01` (no answer) on every further
  exchange, while the sticker is still there. Phones read the same stickers
  fine.
- Placed over the antenna's **edge** (its conductor trace), init and the
  authenticated read completed. A few millimetres off, it failed again.
- Conclusion: the card-sized loop antenna couples too weakly to keep a small
  424 powered through a session. The protocol code is not the problem.

Before choosing tags for production, test a **card-sized** NTAG 424 DNA, or
improve the field (PN532 supply voltage — many modules are stronger at 5 V —
antenna tuning, distance through the case). Payments need one reliable
session per tap.

Also seen once: after a failed card session the I²C bus stayed stuck (SCL
held low; PN532 and the DS3231 RTC at `0x68` both dead, `SAM configuration
failed` at boot). Reflashing or resetting the ESP32 did not clear it; a full
power cycle did.

## Next steps

1. **Test payments on hardware.** A payment reuses the read's Key 1
   session: read (5 exchanges) + `WriteData`; the verify read in the same
   session is answered from the written image (the write's response MAC
   proves it stored). Measured with a card (2026-12-03), after the PN532
   link fixes (400 kHz I²C, responses read only as long as the caller's
   buffer, no sleep per command): read ~160 ms, charge from tap to new
   balance ~210 ms. A charge worked on hardware. Check a top-up, a cash-out,
   pulling the card during the write (the retry must not charge twice: it
   finds the target already written), and re-presenting it after a failure.
   Use a card-sized 424 or the sticker over the antenna's edge.
   Recovery (a card that drops out is brought back with an RF field reset
   and polled for within 1.5 s) was checked on hardware with injected
   faults: field lost before the write → written once on the retry; field
   lost right after the write → "card already holds the pending image", no
   second write; both without the WRITE_FAILED screen.
2. **Production master key.** The `ntag_key` on the test terminal is a test
   key. Generate a new one (`openssl rand -hex 16`), provision the *same* key
   on every terminal (`device_config/ntag_key`, 16-byte `hex2bin` blob in the
   gitignored `nvs_data.csv`), and back it up. Without it, initialized cards
   can never be written, re-initialized or reset again.
3. **Remaining hardware checks:** phone tap on an initialized sticker (URL
   shows 0 €), crew init ignoring a 424, EV1 cards and Wallet passes
   unaffected.

## Host tests

- [`tests/ntag424`](../tests/ntag424/README.md) (`sh tests/ntag424/run.sh`,
  needs a host mbedtls 3.x) checks the 424 driver against the NXP AN12196
  worked examples (auth, session keys, MAC, encrypted ChangeFileSettings /
  ChangeKey, CRC32) and runs init, read and payment flows against a
  simulated tag that enforces the datasheet's access rules: one write and
  no further exchange per payment, lost write responses, changed contents,
  stale sessions from earlier taps, and the tag leaving mid-payment.
- `tests/rfid` and `tests/pn532` cover the EV1 path and the PN532 driver;
  the RFID suite stubs the 424 driver.
