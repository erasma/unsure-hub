# SureFlap Cat Flap Connect — Local 802.15.4 / MiWi Protocol Reference

This document summarizes the over-the-air protocol used between a **SureFlap Microchip Cat Flap Connect** (tested: one flap taking [register writes](#frames) and one taking [records](#records); the Pet Door Connect and other SureFlap devices are expected to be similar but untested) and a local coordinator emulated on an **ESP32-C5**.

---

## 1. Radio & Link Layer (IEEE 802.15.4 / MiWi)

* **Standard:** IEEE 802.15.4 (2.4 GHz O-QPSK)
* **Channel:** `15` (2425 MHz)
* **PAN ID:** `0x3421`
* **Coordinator Short Address:** `0xfffe`
* **Coordinator EUI-64:** the flap remembers it, so keep it constant once paired. The first release used `80:1f:12:ff:fe:xx:xx:xx`; an official hub captured later used another prefix. A coordinator using the address of the previous hub takes its flap over without a new pairing; the ESP32-C5 also pairs a flap anew with whatever address it has (by default `80:1f:12:ff:fe` and the last three bytes of its own MAC), after the button of the flap or its batteries.
* **Check-in Cadence:** Once associated, the flap wakes every few seconds (**5.56 s** reported for the first release, about 5 s observed later) and sends a `0x08` online beacon.
* **Reply timing:** the flap misses a reply sent at once. With the ESP32-C5, it did not associate without delay and did with **3 ms** before the reply; the firmware applies this delay to every frame.
* **Radio sharing:** the ESP32-C5 has one radio for Wi-Fi and 802.15.4. Without coexistence arbitration (`esp_coex_wifi_i154_enable`), about half or more of the Wi-Fi packets were lost. The firmware uses it with Wi-Fi modem sleep.

### Pairing & Session Handshake

The beacon and association replies below follow captures of one official hub with one Cat Flap Connect; the first release used `0x45` in the beacon and `{ 0x02, 0xfe, 0xff, 0x00 }` for the association. The check-in and data replies are those of the first release.

1. **Beacon Request (`0x07 0x2f`):** Flap scans on Channel 15 when the settings button is pressed or when its hub is unreachable. Two forms were captured: broadcast (short address `0xffff`), and addressed to the extended address of its hub with a MAC ACK request. Coordinator responds with a beacon `{ 0xff, 0x4f, 0x00, 0x00, 0x7e, 0x02, 0x00 }` (superframe, GTS, pending addresses, 3-byte payload). The firmware answers `0x01` instead of `0x02` to a request ending in `0x0f`.
2. **Association (`0x01 ...`, MAC command frame):** Coordinator responds with `{ 0x02, 0x01, 0x00, 0x00 }` (short address `0x0001`, success).
3. **Start (`0x13 <ctr> ...`):** Coordinator responds with `{ 0x14, <hub_txseq>, <ctr>, 0x00 }`, MAC ACK requested. This step did not appear in the official hub capture.
4. **Periodic Check-in (`0x08 <ctr> <flags> <0xbe|0xbf> <HH> <MM> ...`):** `HH MM` is the flap clock, in clear. A flap set by an official hub showed UTC.
   * Nothing to send and bit 0 of `<flags>` clear: Coordinator replies `0x0a <hub_txseq> <dev_ctr>` (flap returns to sleep).
   * Bit 0 of `<flags>` set, or command pending: Coordinator replies **`0x09 <hub_txseq> <dev_ctr>`** ("stay awake, data pending").
   * Flap stays in RX for ~100–200 ms. Coordinator waits ~15 ms, then sends the `0x01` command frame (MAC ACK requested).
   * Flap acknowledges with a MiWi **`0x02`** frame; coordinator closes the window with `0x0a`.
   * On the next check-in, the flap echoes back the updated register(s) as `0x84` Report frames.
   * [Records](#records) are sent differently: as the reply to the check-in itself.
5. **Data (`0x01 <seq> ...`):** Coordinator acknowledges with `0x02 <hub_txseq> <seq> 0x00`.

**Not understood yet:**

* The official hub answered check-ins with a counter of its own (4 bytes for `0x09`) and ended its data acknowledgement with `0xff`. Copying this made the flap repeat the same report forever.
* Right after the flap rejoined it, and at other times, the official hub sent an 18-byte message starting with `0x0e` (a sequence number and a 16-byte `SecurityKey` XOR `IrViNeCeNtReDrYd`), answered with `0x03` before the flap used another session. In records mode the flap requests it with check-in `<flags>` `0x03` (`DEVICE_SEND_KEY`); the PIN_CIPHER build answers that directly with a fresh random key and retries until the flap ACKs it.
* The flap used for these captures was not seen sending the 24-byte movement report that completes the key, only [long reports](#long-reports) of 38, 69 and 83 bytes. The 83-byte one is not decoded.

<a id="frames"></a>

## 2. Application Frame Format & Per-Session XOR Obfuscation

Application payloads start with `0x01`. This section and the register map describe the frames reading and writing one register; [long reports](#long-reports) and [records](#records) come after.

```
Byte:   0    1     2    3     4      5      6      7      8      9     10..(L-2)   L-1
      +----+-----+----+----+------+------+------+------+------+------+-----------+-----+
      | 01 | seq | H0 | H1 | len2 |  op  | regH | regL | 0x00 | rlen |  data...  | chk |
      +----+-----+----+----+------+------+------+------+------+------+-----------+-----+
       \____ cleartext ___/ \________________ XORed with session keystream k[4..L-1] ___/
```

* **`0x01`**: Data frame marker.
* **`seq`**: Rolling sequence counter.
* **`H0 H1`**: 2-byte session identifier. Rotates whenever the flap re-pairs (or batteries are pulled), along with the XOR keystream `k[4..]`.
* **`len2`**: `frame_length - 2` (encrypted with `k[4]`).
* **`op`**: Operation code (encrypted with `k[5]`):
  * `0x84` (`132`): Register Report (flap → hub)
  * `0x02` (`2`): Write Register (hub → flap)
* **`regH regL`**: Big-endian 16-bit register address (`k[6]`, `k[7]`).
* **`0x00 rlen`**: Big-endian 16-bit register data length (`k[8]`, `k[9]`).
* **`data...`**: `rlen` bytes of register payload (`k[10..10+rlen-1]`).
* **`chk`**: Single-byte XOR checksum (`k[L-1]`).

### Universal XOR Checksum Invariant

Across all frame lengths `L` and both opcodes (`0x84` report and `0x02` write):

$$\bigoplus_{i=4}^{L-1} \text{plain}[i] = \text{0x2C}$$

Equivalently, for any fixed frame length `L` within a session, the XOR of all ciphertext bytes `raw[4..L-1]` is a constant:

$$\bigoplus_{i=4}^{L-1} \text{raw}[i] = \text{0x2C} \oplus \bigoplus_{i=4}^{L-1} k[i]$$

For 12-byte single-register frames (`rlen = 1`, such as a write of the lock mode), once `chk12 = XOR(raw[4..11])` is observed from any 12-byte report, byte 11 of any outbound 12-byte command is simply:

$$\text{raw}[11] = \text{chk12} \oplus \bigoplus_{i=4}^{10} \text{raw}[i]$$

### Auto-Learning a New Session Keystream

Whenever a flap pairs or rotates `H0 H1`, the keystream bytes `k[4..11]` needed for full decoding and 1-byte register writes can be recovered automatically without knowing the hub's master secret:

1. Any `0x84` report gives `k[4] = raw[4] ^ (L - 2)`, `k[5] = raw[5] ^ 0x84`, `k[8] = raw[8] ^ 0x00`.
2. Any 24-byte movement frame (`reg 1024 = 0x0400`, `rlen = 13`) gives `k[6] = raw[6] ^ 0x04`, `k[7] = raw[7] ^ 0x00`, `k[9] = raw[9] ^ 13`, and `k[11], k[12]` from the local `HH:MM` timestamp.
3. Any 12-byte register frame gives `chk12 = XOR(raw[4..11])`, which then solves `k[10] = chk12 ^ 0x2C ^ XOR(k[4..9], k[11])`.

---

## 3. Verified Register Map (Cat Flap Connect)

| Register | Hex | Length | R/W | Description |
|---:|---|---:|---|---|
| `33` | `0x0021` | 3 or 5 | R | Hourly battery ADC (`V = 2.1075 + adc * 0.0225`), followed by clock `HH`, `MM` (and lock mode + reg 37 in 5-byte form) |
| `34` | `0x0022` | 1 | R/W | Internal clock **Hour** (`0..23`) |
| `35` | `0x0023` | 1 | R/W | Internal clock **Minute** (`0..59`) |
| `36` | `0x0024` | 1 | R/W | **Lock Mode**: `0`=Unlocked, `1`=Keep In, `2`=Keep Out, `3`=Locked Both, `4`=Curfew *(physical rotary dial must be in Position 1)* |
| `40` | `0x0028` | 1 | R | Lock-out / pin status reported after lock state changes |
| `321` | `0x0141` | 6 | R | Stored default/backup curfew block |
| `519` | `0x0207` | 6 | R/W | **Curfew block**: `[state, lock_hr, lock_min, unlock_hr, unlock_min, flag]` (`state`: `1`=off, `2`=on, `3`=paused/overridden) |
| `520` | `0x0208` | 1 | R/W | Curfew **Lock Hour** (`0..23`) |
| `521` | `0x0209` | 1 | R/W | Curfew **Lock Minute** (`0..59`) |
| `522` | `0x020a` | 1 | R/W | Curfew **Unlock Hour** (`0..23`) |
| `523` | `0x020b` | 1 | R/W | Curfew **Unlock Minute** (`0..59`) |
| `528 + 3*(n-1)` | `0x0210+` | 3 | R | Pet slot `n` (`1, 2, ...`) movement follow-up (`HH`, `MM`, direction) |
| `621` | `0x026d` | 9 | R | Unknown / unchipped pet exit (`HH`, `MM`, ...) |
| `634` | `0x027a` | 16 | R | Hourly curfew telemetry (`byte 10 == 0x02` → open, otherwise locked) |
| `1024` | `0x0400` | 13 | R | Movement trigger (24-byte frame with `HH`, `MM`, direction nibble `1`=in, `2`=out) |

> **Tip:** Writing individual 1-byte registers (`520`, `521`, `522`, `523`, `519`) only requires keystream bytes `k[4..11]` and `chk12` — and after each write, the flap echoes back the full 6-byte `reg 519` block so you can verify every byte live.

---

<a id="long-reports"></a>

## 4. Long reports

Observed with one flap over one evening: treat the layout as a working hypothesis. Offsets are those of the application payload (byte 0 = `0x01`).

A report of `7 + 31 × N` bytes (38, 69...) is a 6-byte header, `N` records of 31 bytes and a checksum. Byte 4 is the length (`L - 2`) XORed with `k[4]`, and the XOR of `raw[4..L-1]` is constant for a given length, as for the other reports. Offsets within a record, the first one starting at byte 6:

| Offsets | Content |
|---|---|
| 3..4 | event counter, consecutive |
| 5..8 | time of the flap, packed: `year-2000` (6 bits), month (4), day (5), hour (5), minute (6), second (6), little endian |
| 17..18 | direction: the values of a pet going out and coming in differ by the lowest bit of both bytes |
| 19..24 | chip number, see below |

The records are encrypted with the session keystream, so the same chip or direction has different bytes in the first and in the second record, and after a new pairing. The time of the record is not used (the hub keeps the reception time).

**Chip number.** A record without a chip follows most passages, and its chip bytes are all zero before encryption: as received, they are the key of that position. XORed with it, the chip bytes of a pet give its number:

* a microchip number of 15 digits (3 digit country code, 12 digit number) is the 48-bit value `country × 2^38 + number`, little endian. For example `004000000000001` is `01 00 00 00 00 01`;
* the tag seen with another type is 5 bytes, written as 10 hexadecimal digits, followed by a zero.

This was checked against the numbers of two cats and of one tag. The hub finds the key by itself. With the [command key](#records), which reads the direction of the first record, a first record whose direction ends in `02` has no chip, and gives the key of its position at once. The second record of a report, which that key does not reach, has been one without a chip in every report so far: its chip bytes are taken as the key of its position once they are the same after two different pets went through. Without the command key the hub looks for the received value which, taken as "no chip", turns others into configured numbers. Without them, it needs two others becoming microchip numbers of the home country or of a manufacturer (codes 900 to 998), none more frequent than that value, or a single one much less frequent. A wrong value could otherwise produce numbers that look valid.

**Direction.** The [command key](#records) decrypts it in the first record. For the others, and without that key, the user tells for one passage per record position whether the pet went out or came in, on the status page.

Limits seen so far: without the key, a pet looking through the flap can give the same bytes as a pet going out; a chip moved by hand does not always behave like a pet.

---

<a id="records"></a>

## 5. Records

Worked out from one flap and its official hub over one afternoon (`src/record.c`). Long reports are lists of records; offsets below are those of the application payload (byte 0 = `0x01`), and every byte from 4 on is XORed with the keystream of the session, the same in both directions.

* Byte 4 is the length (`L - 2`), byte 5 is the same in every frame of a session.
* The XOR of the plain bytes `4..L-1`, byte 5 left out, is `0xb9` in a command of the hub and `0xbe` in a report of the flap.
* A command of the hub gives the first byte of the session XORed with `0x07`.

**Report of the flap:** from byte 6, records `[length of what follows][type][0][number, 2 bytes LE][time, 4 bytes][data]`.

**Command of the hub:** one record without its length, from byte 6: `[type][0][number][time][data]`.

| Type | Record | Data |
|---|---|---|
| `0x00` | acknowledgement (length 11) | type of the acknowledged record, two zeros; the number is that of this record |
| `0x01` | request, a command of the hub only | `11 00 ff` asks for the chips of the flap, see below |
| `0x07` | set the time, a command of the hub only (length 20, data of 5 bytes) | seen at pairing and sent from the unsure hub, which the flap acknowledges and follows, see below; read like PetHubLocal's `Time` |
| `0x09` | registers, a command of the hub only (length 20, data of 5 bytes) | seen once, at pairing, see below |
| `0x0c` | battery (length 24) | voltage in mV, 4 bytes LE, at offsets 15..18 of a report starting with it; the rest is not understood |
| `0x0d` | state of the flap (length 30), sent after a change of the lock | one of its bytes follows the lock mode |
| `0x11` | setting (length 18) | target (7 bytes), value, place, end |
| `0x13` | passage (length 30) | see [long reports](#long-reports) |

The time is that of the long reports (year, month, day, hour, minute, second), in UTC.

| Setting | Target | Value | Place | End |
|---|---|---|---|---|
| lock of the flap | `00 00 00 00 00 00 07` | `0x03` Keep In, `0x04` Locked, `0x05` Keep Out, `0x06` Unlocked | `0` | `2` |
| access of a pet | chip number (6 bytes) and type (`1` microchip, `3` other tag) | `0x02` outdoor, `0x03` indoor only, `0x05` keep out, `0x04` locked (the last two never seen from another hub: sent by this firmware and checked at the flap) | the chip's, in the memory of the flap | `0` |

The record types and these values agree with the `0x0c`, `0x11` and `0x13` messages decoded by [PetHubLocal](https://github.com/plambrechtsen/pethublocal), which also gives `0x04`, now seen from the official hub as the lock of the flap (Locked, both ways: target `00 00 00 00 00 00 07`, value `04`, place `0`, last byte `2`; the flap echoed it with value `04` and the usual `0` at the end), and a curfew record `0x12` with four lock and unlock times (layout in **Curfew** below; the full command is decoded from plain `0x17` frames while listening).

**Direction of a passage:** offsets 23..24 of a report starting with it, `00 00` going out and `01 01` coming in, as PetHubLocal gives them. With a pet's chip, `02 00` was seen when it looked through the flap or could not go out (locked), and `02 01` when it could not come in (kept out); records without a chip end in `02`.

A flap answers a setting with a report starting with the same record, its last byte `0`, followed by acknowledgements. The official hub then acknowledged the setting and state records; the flap did not repeat them when this was left out.

A setting which changes nothing is only acknowledged: a 19 byte report with the acknowledgement of the command (type `0x00`, its number, data `11 00 00`).

**Chips of the flap:** a command of type `0x01` with the data `11 00 ff` (as PetHubLocal asks for them) makes the flap send its memory, one setting record per place from place `0`. The first report holds the acknowledgement of the request (type `0x00`, number of the request, data `01 00 00`) and the record of place `0`; the next ones hold one record each (26 bytes), followed by the record of a passage made meanwhile (57 bytes), which the command key does not reach. The flap sends a record once the previous one is acknowledged: type `0x00`, the number of that record, data `11 00 00`. Place `0` is the flap itself, chips follow from place `1`, and an empty place has the target of the flap. The flap was read up to place `13`; it can hold 32 chips.

**When to send:** the official hub sent a command as the reply to a check-in (`0x08`), which the flap acknowledged (`0x02`) before the hub sent `0x0a`. The flap ignored a command sent after `0x09`.

**Format of the frames, by length** (captures of 2026-12-08, about 1 500 lines, among them a whole pairing with the official hub). A frame using registers is 12, 13, 15, 16 or 24 bytes long. The flap of the records sent 19 to 83 bytes (most often 26, 38 and 69), and the official hub 2, 18, 20, 25 and 59, with no frame of a register length, from the first data after `start` of the pairing (a report of 75 bytes) on. So this flap speaks records only, and the method which learns a key from a register report and a movement frame does not apply to it. No version of its firmware was found in its reports, so whether another flap sold under the same name speaks registers only is not known.

**Asking for a state** (2026-12-09, from the unsure hub, form field `state=0b` of `/command`, a test with no button). The request is the memory request with the type asked for: type `01`, data `<type> 00 ff`. PetHubLocal's site lists `0b` as the boot information of the Cat Flap (hardware, firmware, entity type) and `0c` as the battery. The flap answered `0b` with an acknowledgement (19 bytes, record of 11, type `00`, data `01 00 00`) and a 75-byte report: a record of 67 bytes (`0x43`) of type `0b`, number `0x0029`, whose data start `0b 00 00 00 | 4f 01 00 00 | a6 01 ..` as far as the key reads (bytes up to 24). Read from the type, as the site gives the offsets, that would be hardware `0x0b` = 11 and firmware `0x014f` = 335, then `0x01a6` = 422 (unknown); the offsets are a guess, only the layout of the record and the value 67 match the site. The key stops there, so the entity type (byte 64 of the record) is not read. Acknowledging that record with the wrong type made the flap go on with records of settings (18 bytes, type `11`, numbers `0x2a`, `0x2b`...), as it does when the memory is read; nothing was changed in it. In a report of the flap a record starts with its length (byte 6) then its type (byte 7), number at 9..10.

**Pairing and deleting a pet** (captured with the official hub, this hub listening; the key of each session was rebuilt from the date, the acknowledgements and a known chip).

* The flap asks for a hub with `beaconreq`; the official hub answers with a beacon and an association, then opens sessions with `0x0e` messages, one every 5 to 30 seconds at first. Six sessions followed in the first minute.
* In the first session the hub sent, within seconds, a command of type `0x09`, a request `01` (`11 00 ff`), a command of type `0x07` and acknowledgements, then went on reading the chip memory. The types `0x09` and `0x07` come from the lengths and the numbers (consecutive command numbers); they fit PetHubLocal's "registers" and "Set Time" but were not checked against the flap. The time of the flap was UTC and correct before and after the pairing. Sent from the unsure hub (2026-12-08), the `0x07` command sets the clock of the flap: with the time of the hub moved by -35 minutes the flap, which was right to a few seconds, wrote reports 35 minutes behind (read from the record time, bytes 11 to 14 of the first record of a report, with the command key), and the right time brought it back. The command is acknowledged either way and the clock goes backwards as well. Moving the clock to the supposed curfew (the last one set on the official hub, 06:00-06:10 in UTC+1, so 05:00-05:10 UTC) showed no curfew applied by the flap: with the flap unlocked, no lock mode was reported when its clock went through 05:00, and a pet went out at 05:03 on its clock. The flap either holds no such curfew or does not apply it by itself; which of the two was not told. The data of the `0x07` command read `00 00 00 00 03` in the later sessions (keys rebuilt from a lock command and its echo): the reading `18 00 00` first given for this pairing used key bytes that were not verified and is dropped; what the last byte means is not known. The time zone set on the official hub (Paris, Dublin, Sydney tried) changed neither these data nor the time of the records, which stayed UTC, and the flap clock stayed UTC: the zone is not sent to the flap.
* The records of the hub carry the time in UTC, whatever the time zone shown by a hub.
* **Deleting a pet** is a type `0x11` command of 25 bytes with the same layout as an access: the chip as target, then a profile byte, the place in the memory of the flap (3, 6 and 5 for the three chips deleted), and the last data byte. The profile and the last byte, identical in the three commands, were not read separately: their XOR is `0x19`. An access command of the official hub (Test set to indoor only after it was added again: value `3`, place `3`, last byte `0`) ends in `0`, so a deletion is value `0x19` with the same last byte. Sent from the unsure hub for the chip of one pet (place 3, command key of the session), the flap reported the setting with the value `0x19` five seconds later and the hub took the chip off its access list; adding the chip back with the button of the flap made the hub read the memory of the flap again by itself. The memory of the flap, read to the end (about six minutes: one request every ten seconds, one per place), gave the chip the access Unlocked; the indoor only seen during the reading was a state of the hub, not of the flap. The flap acknowledged each command (type `0x00`, data `11 00 00`) without repeating the record. The number of the commands of the hub went up by 2 between deletions.
* **Adding a pet** is started at the flap with its button (told by the user), not by the hub: the capture holds no type `0x11` command, only one type `0x09` command, whose data is `0b f4 01 00 00` (`f4 01` is 500 little endian, which PetHubLocal also notes for a register of this type) and which the flap echoed in its next report, and acknowledgements. The flap then sent a record of type `0x16` and length 18 (data not understood: it does not hold the chip), and 3 seconds later a type `0x11` record with the chip as target, value `02` (outdoor access) and the place. So the hub does not send the chip when a pet is added: the flap learns it itself and the hub reads it from that report. A report starting with a type `0x16` record was seen only here.
* **Curfew** (type `0x12`, 59 bytes): later fully decoded from plain `0x17` frames sent while listening (exact layout and times in the bullet below). The earlier XOR-only reading with the key up to byte 16 already showed the four 9-byte entries and their UTC times, state `3` on or `6` off, and an unused entry like `12:00-12:05` off. A type `0x07` command (data `00 00 00 00 03`) followed some curfew commands by 2 to 10 seconds and not others: the time is not sent with every curfew, and what triggers it is not known. The flap acknowledged each curfew command (type `0x00`, data `12 00 00`).
  Every command carries all four entries, whatever the one changed: position N of the official hub is entry N-1, and a modified entry is sent with the others as they are (two commands of the same session, the second setting position 4 after position 3, differ only by the state byte of entry 2, `3` on to `6` off, and by the times and state of entry 3). PetHubLocal writes an unused entry as `00 00 42 00 00 00 42 00 06` (state `6`, off). Deleting every curfew was seen to send only the type `0x09` and `0x07` commands, no type `0x12`. Reading a curfew now needs no deep key while listening to plain `0x17` frames; writing one from this hub still needs the keystream to byte 57, so the hub applies the curfew itself.
* The checksum rule above held for these commands too: the XOR of all plain bytes `4..L-1`, byte 5 left out, byte `L-1` included, is `0xb9`.
* **Curfew (`0x12`, 59 bytes):** header as above, then byte 6 = `0x12`, byte 7 = `00`, bytes 8..9 = number LE, bytes 10..13 = the hub's creation time packed as below, bytes 14..21 = `00 00 00 00 00 00 07 00` in every capture so far, bytes 22..57 = four 9-byte entries, byte 58 = the `0xb9` checksum. Entry offsets are 22, 31, 40 and 49: start packed time LE at +0..+3, end packed time LE at +4..+7, state at +8 (`03` keep-in / on, `06` unlocked / off). The packed times are UTC with bits 26..31 = year-2000, 22..25 = month, 17..21 = day, 12..16 = hour, 6..11 = minute, 0..5 = second. Decoded plain examples from 2026-12-15: the first window `2026-12-15 21:15:00 -> 01:30:00` (state `03` in one command, `06` in another); unused windows come as `12:00:00 -> 12:01:00`, `13:00:00 -> 13:01:00`, `14:00:00 -> 14:01:00`, state `06`. The earlier "hour mod 8" reading came from taking the two low hour bits in the wrong place; the day, hour, minute and second are all present in bytes 22..24, and the year and month high bits in byte 25.

**Command key.** A setting command, the report answering it and the acknowledgement of that report give the keystream of bytes 4 to 24, enough to send settings: the length, the types and zeros of the acknowledgement, the date, the number repeated by the acknowledgement, and the record repeated one byte further by the report. The checksum of both commands and the meaning of the decoded setting check the result.

---

<a id="listening-diagnostics"></a>

## 6. Listening diagnostics: missed keys, recovery and radio counters

While the board listens (`listening: true`) it hears both the official hub and the flap. The hub's
`0x17` frames are decrypted with the key ring learned from `0x0e`; the following diagnostics show
when that fails and when a later key recovers a retained frame.

### Missed key (`keymiss`)

The shared sequence ring (`SEQ_HISTORY = 64`) records hub-originated frames and this board's own
`hub_tx()` transmissions. When the flap sends `PACKET_DATA_ACK` (`0x02`) or `PACKET_ACK` (`0x03`),
the acknowledged hub sequence is `p[2]`. The firmware looks for the newest matching sequence in the
last 60 s:

* If it was heard (or sent by this board) and processed, nothing is logged.
* If the newest matching frame is a `0x17` that failed to decrypt, it logs
  `keymiss flap acked hub seq <xx>, decrypt failed`.
* If no matching frame was heard or sent, it logs
  `keymiss flap acked hub seq <xx>, frame not heard`.

Repeated retries of the same ACK are debounced for 2 s. This is a diagnostic only: a frame that was
never heard cannot be reconstructed, but a heard `0x17` that failed to decrypt can be recovered once
the right key arrives.

### Recovery of failed `0x17` frames (`key-recovered`)

Failed `0x17` frames are kept in an 8-slot rolling ring (`wire`, source/destination, RSSI and time).
When a newly learned `0x0e` key is added to the key ring, every retained frame is retried against
the current key ring. A frame that now decrypts to valid synthetic plaintext with `b[2] != 0` is
processed and logged as:

```
key-recovered seq <xx> type <xx> decrypted after a new key was learnt
```

* `type 13` (hub command): logged as `wire` and `txcmd`, added to the capture, dispatched to the
  bridge and noted as a seen hub sequence.
* `type 14` (flap report): logged as `wire` and `data`, added to the capture, acknowledged with
  `0x02` when transmission is allowed, checked for session changes and dispatched to the bridge.

`enc_ok` is incremented and `enc_fail` decremented for each recovered frame; the slot is released.
Frames that still do not decrypt or have an unknown decrypted type stay in the ring for a later key.

### Radio counters and capture

`/api/log` and `/api/status` expose a `radio` object with:

| Field | Meaning |
|---|---|
| `started` | radio initialised |
| `channel` | 802.15.4 channel |
| `frames` | total received frames |
| `dropped` | frames dropped by the radio receive buffer |
| `short_frames` | frames too short to parse |
| `ignored_frames` | malformed, wrong-network or otherwise ignored frames |
| `key_frames` | `0x0e` key frames seen |
| `enc_ok` / `enc_fail` | `0x17` frames decrypted successfully / failed |
| `last_rssi` | RSSI of the last received frame |
| `tx_done` / `tx_failed` | radio transmit completions / failures |
| `last_tx_err` | `esp_ieee802154_tx_error_t` from the last failed transmit |
| `last_tx_ret` | `esp_ieee802154_transmit()` return code, 0 = accepted |
| `last_tx_us` | time of the last completed transmit (microseconds) |

The capture holds the newest 32 wanted frames (rolling window). On a session change, old `txcmd`
and `data` frames are dropped, while `txkey`/`rxkey` and `unknown` frames are preserved.
`/api/status?nocapture=1` returns capture metadata without the frame list.

A plaintext curfew command (`0x12`, 59 bytes) that decrypts completely is also logged as
`curfew data (number <n>): ...`, with each of the four 9-byte windows formatted as a date/time range
and its state. A short `0x12` command logs the partial first-window hint instead.
