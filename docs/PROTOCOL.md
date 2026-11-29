# SureFlap Cat Flap Connect — Local 802.15.4 / MiWi Protocol Reference

This document summarizes the over-the-air protocol used between a **SureFlap Microchip Cat Flap Connect** (tested; the Pet Door Connect and other register-based SureFlap devices are expected to be similar but untested) and a local coordinator emulated on an **ESP32-C5**.

---

## 1. Radio & Link Layer (IEEE 802.15.4 / MiWi)

* **Standard:** IEEE 802.15.4 (2.4 GHz O-QPSK)
* **Channel:** `15` (2425 MHz)
* **PAN ID:** `0x3421`
* **Coordinator Short Address:** `0xfffe`
* **Coordinator EUI-64:** the flap remembers it, so keep it constant once paired. The first release used `80:1f:12:ff:fe:xx:xx:xx`; an official hub captured later used another prefix. A coordinator using the address of the previous hub takes its flap over without a new pairing.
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
5. **Data (`0x01 <seq> ...`):** Coordinator acknowledges with `0x02 <hub_txseq> <seq> 0x00`.

**Not understood yet:**

* The official hub answered check-ins with a counter of its own (4 bytes for `0x09`) and ended its data acknowledgement with `0xff`. Copying this made the flap repeat the same report forever.
* Right after the flap rejoined it, the official hub sent an 18-byte message starting with `0x0e`, which this firmware does not send.
* The flap used for these captures was not seen sending the 24-byte movement report that completes the key, only [long reports](#long-reports) of 38, 69 and 83 bytes. The 83-byte one is not decoded.

<a id="frames"></a>

## 2. Application Frame Format & Per-Session XOR Obfuscation

Application payloads start with `0x01`. This section and the register map describe the frames reading and writing one register; [long reports](#long-reports) come after.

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

This was checked against the numbers of two cats and of one tag. The hub finds the key by itself: it looks for the received value which, taken as "no chip", turns others into configured numbers. Without them, it needs two others becoming microchip numbers of the home country or of a manufacturer (codes 900 to 998), none more frequent than that value, or a single one much less frequent. A wrong value could otherwise produce numbers that look valid.

**Direction.** The hub does not decrypt it: the user tells for one passage per record position whether the pet went out or came in, on the status page.

Limits seen so far: a pet looking through the flap can give the same bytes as a pet going out; a chip moved by hand does not always behave like a pet.
