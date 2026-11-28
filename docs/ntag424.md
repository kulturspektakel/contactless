# NTAG 424 DNA cards — status and next steps

New regular cards can be NTAG 424 DNA, next to the Ultralight EV1 cards.
Crew cards stay EV1 (or Wallet passes). The design rules (keys, access
rights, init order, what never to do) are in the "NTAG 424 DNA cards"
section of [`CLAUDE.md`](../CLAUDE.md); the driver is
[`main/ntag424.c`](../main/ntag424.c).

## Status (2026-11-28)

| Area | State |
| --- | --- |
| Detection (blank / ours / foreign / not a 424) | done, works on hardware |
| Init (blank → ours, resumable; re-init of ours) | done, completed on hardware once |
| Authenticated read (Key 1, MAC'd) + `parse_card` | done, works on hardware |
| Crew init ignores 424s | done, not yet checked on hardware |
| Payments (`WRITE_CARD`) | **not implemented** — `rfid.c` `write_card()` fails them on purpose |

The payload in the NDEF file is byte-for-byte the EV1 format
(`https://kult.cash/$$/<23 chars>`, salted SHA-1 signature), so the website
needs no changes. No SUN/SDM.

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

1. **Payments on 424 cards**, built around **one authenticated Key 1 session
   per tap**: MAC'd read of the card image, the single-frame `WriteData`, and
   the verify read in the same session. Today each operation re-selects,
   re-checks the UID via GetVersion and re-authenticates (~8 exchanges,
   ~160 ms each time). Reading in the same session as the write also
   guarantees the balance being charged came from that card.
   - Keep the session for one PN532 activation; wipe it on deselect, card
     removal or re-poll. Any card error ends the session on the card, so a
     retry must authenticate again.
   - Let the 424 write verify in-session and report that, so `rfid.c` can
     skip its generic full re-read for 424s — but keep updating
     `current_card`, which the state machine reads after `WRITE_SUCCESSFUL`.
   - Remove the "payments not implemented" placeholder in `write_card()`.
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
  ChangeKey, CRC32) and runs the init/read flows against a simulated tag
  that enforces the datasheet's access rules. Extend it with the payment
  write when that lands.
- `tests/rfid` and `tests/pn532` cover the EV1 path and the PN532 driver;
  the RFID suite stubs the 424 driver.
