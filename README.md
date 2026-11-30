# Unsure Hub — local ESP32-C5 hub for SureFlap Cat Flap Connect

A **$7, 100% local replacement for the SureFlap / Sure Petcare Connect Hub** built on an **ESP32-C5** (dual-band 5 GHz Wi-Fi + IEEE 802.15.4) that talks directly to **Home Assistant** over MQTT.

No cloud account, no official SureFlap Hub, no companion server, no TLS hacks, and no subscriptions — just direct 802.15.4 / MiWi communication between your ESP32-C5 and your SureFlap Microchip Cat Flap Connect (Pet Door Connect untested).

```
┌──────────────────────┐   802.15.4 Ch 15 (PAN 0x3421)   ┌────────────────────┐   MQTT Discovery (5 GHz Wi-Fi)   ┌────────────────┐
│ SureFlap Pet Door /  │ ◄─────────────────────────────► │   ESP32-C5 Board   │ ◄──────────────────────────────► │ Home Assistant │
│ Cat Flap Connect     │   check-ins + 0x09 cmd window   │  (ESP-IDF v5.5+)   │        (your MQTT broker)        │  Dashboard     │
└──────────────────────┘                                 └────────────────────┘                                  └────────────────┘
```

## Contents

- [Features](#features)
- [Hardware](#hardware-required--compatibility)
- [Quick start](#quick-start)
- [Home Assistant and MQTT](#home-assistant-and-mqtt)
- [Wireless updates](#wireless-updates-ota)
- [Flap clock](#flap-clock)
- [Curfew](#curfew)
- [Troubleshooting](#troubleshooting)
- [Returning to the official hub](#returning-to-the-official-sureflap-hub)
- [Protocol documentation](#protocol-documentation)
- [Development](#development)
- [Project layout](#project-layout)

## Features

* **Full two-way local control:** Set lock mode (**Unlocked**, **Keep In**, **Keep Out**, **Locked**, **Curfew**) directly from Home Assistant.
* **Native Home Assistant MQTT Auto-Discovery:** a **SureFlap Cat Flap** device with per-pet sensors, battery, curfew, lock-mode `select`, and 1-tap manual in/out Flip buttons — no HA token or YAML needed.
* **Automatic clock sync + onboard curfew:** the hub keeps the flap clock on NTP time, so that a curfew kept by the flap itself runs at the right time even if Wi-Fi or Home Assistant goes down.
* **Real-time pet tracking & telemetry:** per-pet inside/outside state (with an optional toggle mode for Pet Door Connect units that send `0x61` for both entries and normal-speed exits), `0x40` peek (`looked in`) decoding, last event, battery voltage/percentage, flap clock, and curfew state.
* **Pet passages from long reports:** [pets recognised by their chip number](#passages), with the direction told once on the status page.
* **Auto-learning session keystream:** the hub recovers the flap's per-session XOR keystream on pair/re-pair and verifies it against NTP time before writing anything.
* **Wi-Fi and 802.15.4 on one chip:** the ESP32-C5 has a single radio, shared through the ESP-IDF coexistence arbitration with Wi-Fi modem sleep. The hub connects over 5 GHz only.
* **Takes over from a previous hub:** with the radio address of that hub, the flap keeps talking to "its" hub, without a new pairing.
* **Status LED:** on the on-board RGB LED, green while the flap is connected, blinking orange while the hub waits for it, blue in [listening mode](#listening), blinking red without Wi-Fi.
* **Listening mode:** from the status page, the hub stays silent and [logs the exchanges of the flap with another hub](#listening).
* **Web interface and wireless updates:** status page with a radio debug log, configuration page and ArduinoOTA-compatible updates.

---

## Hardware Required & Compatibility

* Any **ESP32-C5** dev board with 4 MB+ flash (e.g., ESP32-C5-DevKitC-1, ~$7) — chosen because it combines **5 GHz Wi-Fi** and **IEEE 802.15.4** on a single chip. **Tested on:** DFRobot **FireBeetle 2 ESP32-C5** (DFR1222). The status LED drives the WS2812 LED on GPIO27 of the Waveshare ESP32-C5-MINI-KIT and of the ESP32-C5-DevKitC-1; on another board, change `HUB_LED_GPIO` in `src/status_led.h` (`-1` disables it).
* **Tested on:** **SureFlap Microchip Cat Flap Connect** (register-based firmware; leave the physical rotary dial in **Position 1 / Unlocked** so the motorized lock pins respond to wireless commands).
* **Untested (may require register/direction adjustments):** SureFlap Microchip Pet Door Connect (DualScan), Microchip Pet Feeder Connect, and Felaqua Connect.
* An MQTT broker (e.g. the Mosquitto add-on of Home Assistant) and NTP access from your network.

> [!WARNING]
> **Pet Safety & Disclaimer:** This is an independent, reverse-engineered open-source project and is **not affiliated with, endorsed by, or connected to Sure Petcare / SureFlap** (all product names and trademarks belong to their respective owners). Software bugs, RF interference, or power loss could cause a flap to lock a pet inside or outside unexpectedly. Always verify lock behavior thoroughly before relying on it, keep the flap's onboard curfew configured as a fallback, and never rely on this project as the sole safeguard for your pet's welfare.

---

## Quick Start

### 1. Flash the ESP32-C5 over USB

With [PlatformIO](https://platformio.org/), from the project folder (on Windows use PowerShell or CMD, not Git Bash):

```bash
pio run -t upload -t monitor
```

Or with ESP-IDF 5.5: `idf.py set-target esp32c5 && idf.py build flash monitor`.

### 2. Configure the Hub

1. Join the open Wi-Fi network **`SureFlap-hub`** (2.4 GHz). A captive portal should open the configuration page; otherwise open **`http://192.168.4.1/`**. If your device cannot join the network, compile the settings into the firmware with [`secrets.h`](#secrets-h) instead.
2. Fill in Wi-Fi (a 5 GHz network), country code, MQTT server and credentials, the pets (one row each: name and, if known, chip number), time zone and an **OTA password**, then save.

Afterwards the hub's page is at **`http://unsure-hub.local/`** (or its IP address): live status, **Configuration** (`/config`) and restart. Configuration and restart are protected by HTTP Basic authentication (user `admin`, password = OTA password). Settings are stored in NVS flash and survive updates.

* **Time zone:** a POSIX TZ string (default `CET-1CEST,M3.5.0,M10.5.0/3`, central Europe; UK: `GMT0BST,M3.5.0/1,M10.5.0`). It must match the flap clock. A flap previously connected to an official hub keeps its clock in UTC: use `UTC0` (times and curfew are then in UTC).
* **Hub radio address:** leave it unchanged, unless the flap [takes over from a previous hub](#take-over).

<a id="secrets-h"></a>

**Optional `secrets.h`:** copy `src/secrets.h.example` to `src/secrets.h` (git-ignored) to compile default settings into the firmware. They apply as long as the hub has saved nothing in flash. It saves all its settings at once, from the configuration page or when a pet or the listening mode changes: the stored values then win.

### 3. Connect the Cat Flap

Open **Debug log** on the hub's status page to follow the connection. The radio starts about 10 seconds after the Wi-Fi connection (`started 802.15.4 on ch 15 PAN 0x3421`), then:

| Line | Meaning |
|---|---|
| `beaconreq` | the flap is looking for a hub |
| `assoc`, then `start` | it is joining |
| `online`, every few seconds | it is connected |
| `data` | it sends reports; **Flap session** appears on the status page |

Lock commands stay refused until the hub has verified the session key against the flap clock across an even and an odd hour. [Automatic clock synchronisation](#flap-clock) starts a few hours later.

<a id="take-over"></a>

#### Take over from a previous hub

This is the method tested with a flap previously connected to an official hub. The ESP32 uses the radio address of that hub, so once the address is set, **the two must never be powered at the same time**, unless the ESP32 is [listening](#listening).

1. On the status page, press **Start listening**: the ESP32 logs the frames and answers none.
2. Plug in the previous hub and wait until the flap is connected to it (press the flap's settings button if needed).
3. In the debug log, find the `listen-hub` line: its **16 digits are the hub address**.
4. **Unplug the previous hub.**
5. Enter the 16 digits, as written in the log, in **Hub radio address** on the configuration page. Saving restarts the ESP32, still listening.
6. On the status page, press **Stop listening**.
7. The flap looks for its hub by itself, in bursts about a minute apart.

#### Pair with the ESP32's own address

Unplug any other hub, then press the settings/cog button of the flap (or power-cycle its batteries if it isn't paired to another hub). This path has not been confirmed with the current replies: if it stops at `beaconreq`, use the take-over method.

<a id="listening"></a>

#### Listening mode

**Start listening**, on the status page, turns the ESP32 into an observer of the flap and another hub, for instance to study what this firmware does not send yet.

* Nothing is sent, not even radio acknowledgements, so the other hub may use the same radio address.
* The debug log shows the frames of both as if they were the ESP32's own: those of the flap as received (`beaconreq`, `assoc`, `start`, `online`, `data`, `ack`, `txcmd-ack`, `resync`), those of the other hub as sent (`txbeacon`, `txassoc`, `txstart`, `txsleep`, `txwake`, `txack`, `txcmd`). `unknown` and `txunknown` are messages the firmware does not name; a frame whose sender cannot be told yet is logged whole, as `raw`.
* Check-ins and the replies sending the flap back to sleep are merged, with a count: only the latest of each is shown.
* The reports of the flap are decoded as usual, so [passages](#passages) are listed and Home Assistant keeps following the pets. Commands to the flap are refused.
* The ESP32 only holds the latest 60 lines. Keep the status page open: it keeps all those it receives, says when some were missed (a browser may slow down a hidden tab), and **Save the log** downloads them. **Clear the log** empties it, on the page and on the ESP32, with the password of the configuration page.
* The mode is kept across restarts and updates. The LED is blue.

Place the ESP32 where it hears both. It shares its radio with Wi-Fi, so a frame can be missed: repeat what you want to capture.

> [!IMPORTANT]
> Start listening **before** plugging in the other hub. If both use the same radio address, unplug the other hub before pressing **Stop listening**, erasing the settings or installing an older firmware, which ignores this mode.

<a id="passages"></a>

#### Pets of a flap sending long reports

Some flaps report their passages in [long reports](docs/PROTOCOL.md#long-reports). The **Passages** section of the status page lists them, newest first; the actions on it are protected by the same password as the configuration.

1. Let the pets go through the flap. The hub finds how to read their chip numbers, and **Pets** on the status page offers each unknown chip with its number: type the name and press **Add this pet**. To tell which key is right, it waits for the passages of two pets whose microchips start with the code of your country (the Wi-Fi country code) or of a manufacturer, or for several passages of one.
2. Numbers can also be typed on the configuration page, in the pet table: 15 digits for a microchip (as on the pet's papers, dots and spaces allowed), 10 hexadecimal digits for other tags. With a typed number, the first passage is enough. In `secrets.h`, the table is `PETS` and `CHIPS`. The lines without a chip are greyed out.
3. On a line matching a passage you saw, press **It went out** or **It came in**. The opposite direction is deduced.
4. The following passages update the pet's location and the last event, in the web page and in Home Assistant.

A line headed **record 2** (second event of one report) has its own direction values: tell its direction once too. After a new pairing the pets are recognised again by themselves; only the directions must be told again.

A pet can also be chosen on a line with **Name chip**: once the hub can read the number, it is stored with the pet like a typed one; before that, the name only holds for the session. **Calibration**, under the list, shows what the hub holds; **Reset the calibration** forgets everything but the pet table.
* Every line of the list is also [published over MQTT](MQTT_HOME_ASSISTANT.md#events-and-debug), whether it is named or not.
* A pet that only looks through the flap can be reported as going out. [Setting its position](MQTT_HOME_ASSISTANT.md#positions) corrects it.
* The time of a passage is the time the hub received it, so passages kept by the flap while the hub was unreachable get the time of the reconnection.

## Home Assistant and MQTT

With MQTT configured, the hub appears in Home Assistant through MQTT Discovery, as a **SureFlap Cat Flap** device: the lock mode, the curfew, the battery, the last event and, for each pet, its location, a flip button, its name and a location setting. Pets are numbered 1 to 8 (the chip slot of a register-based flap), so renaming one keeps its entities and history.

When a pet used another door, set its position with **Pet positions** on the configuration page, applied at once, or from Home Assistant.

The topics, the payloads, the entities and the commands are described in [`MQTT_HOME_ASSISTANT.md`](MQTT_HOME_ASSISTANT.md). An example dashboard section and optional automations are in [`homeassistant/`](homeassistant/README.md).

---

## Wireless Updates (OTA)

The firmware speaks the ArduinoOTA protocol (UDP 3232, announced over mDNS). After the first USB installation, from the project folder:

```powershell
$env:OTA_PASSWORD = "the password set on the hub"
pio run -e esp32c5_ota -t upload                              # to unsure-hub.local
pio run -e esp32c5_ota -t upload --upload-port 192.168.1.42   # or by IP address
```

* Uploads are refused until an OTA password is configured.
* The hub connects back to your computer over TCP: allow Python through the firewall.
* `espota` may report success although the hub rejected the image; an `Unexpected response from device: 'ERROR: ...'` line means the update failed and the previous firmware keeps running.
* A new firmware is rolled back automatically if it restarts before running for 20 seconds with Wi-Fi connected.

---

## Flap Clock

The hub sets the flap clock from NTP time by itself (registers `34` and `35`, local time of the configured time zone):

* after each hub restart,
* once a day, to correct drift,
* at daylight saving time changes,
* when a flap report shows a wrong hour (at most once an hour).

An unattended write with a wrong key would corrupt the clock, and therefore the curfew. The hub only writes once the hourly reports have ruled out every possible hour offset, which takes **up to 9 hours** after pairing. The even/odd check that enables lock commands is weaker: it does not detect even offsets (e.g. a time zone wrong by 2 hours). A later mismatch revokes such a key. The status page shows the synchronisation state.

> [!NOTE]
> The session key is learned by comparing the flap clock with the hub time, so a flap that is **already off by an hour or more** when it pairs (e.g. after a battery change) cannot be synchronised until the two agree.

---

## Curfew

A curfew kept by the flap itself uses the times stored in its registers (`519–523`), which this firmware does not write: the flap keeps those it already has, for instance from an official hub, and the `Curfew` lock mode enables it. Enter the same times as **curfew fallback** on the configuration page: the curfew sensor uses them, because the auto-learned key does not cover the whole curfew register.

### Recommended Setup: Onboard Fallback + HA Control

1. Leave the flap in **Curfew** mode — it will lock and unlock autonomously even if your network or Home Assistant is offline.
2. Use `select.catflap_lock_mode` in Home Assistant whenever you want an ad-hoc override (`Keep In` before a vet trip, `Unlocked` to let a pet out briefly).
3. Enable the safety-net automation in [`homeassistant/packages/sureflap_local.yaml`](homeassistant/packages/sureflap_local.yaml) so an accidental manual `Unlocked` automatically reverts to `Curfew` at curfew start.

---

## Troubleshooting

The hub publishes the messages of its protocol decoding on the `sureflap/debug` MQTT topic and prints them on the USB serial console. The **Debug log** of the status page shows them too, with the radio frames.

* **Mistyped Wi-Fi password or can't reach the hub:** after 3 attempts of 90 seconds without Wi-Fi (about 5 minutes), it automatically re-opens the `SureFlap-hub` access point for 5 minutes so you can fix credentials from a phone.
* **Flap won't connect:** make sure the previous hub is unplugged, then read the **Debug log** of the status page:
  * no frame received: bring the ESP32 closer to the flap and press its settings button once (the green light shows the connection mode);
  * only `beaconreq`, or `start` repeated while failed transmissions increase: the flap probably does not hear the replies; bring the ESP32 closer to it.
* **Forgotten OTA password:** erase the flash over USB (`pio run -t erase`, then `pio run -t upload`) and configure the hub again. All settings and the flap state are lost.
* **Lock commands fail with `waiting for key verification`, or the log says `Holding key`:** by design, the hub waits to confirm the flap's clock across an even and an odd hour before enabling writes, so a wrong time zone or drifted clock can never flip a lock mode. Check the time zone setting, that the hub shows the right time, and that the flap clock matched it when pairing.
* **Lock commands confirm in HA, but the physical pins don't move:** make sure the flap's physical rotary dial is in **Position 1 (Unlocked)** — other dial positions override wireless lock commands. Also check battery voltage (below `4.9 V` the motor can stall).
* **Entries work, but exits are never detected:** some Connect units emit `0x61` for both entries and normal-speed exits (`0x40` for peeks, `reg 621` only for fast unchipped exits). Tick **Toggle inside / outside** on the configuration page so `0x61` toggles `inside ↔ outside` while unlocked and forces `in` during Curfew / Keep In / Locked. Use the `button.catflap_pet_<slot>_flip` buttons for manual corrections.
* **Duplicate `_2` sensors in Home Assistant:** make sure no other bridge publishes to the same broker, remove the stale entities (**Settings → Devices & services → Entities**), and restart the hub.
* **Curfew or clock stopped working after changing batteries:** removing the 4× C-cell batteries resets the flap's internal clock and onboard curfew schedule, which this firmware [does not write](#curfew); see the note under [Flap Clock](#flap-clock) about the clock.

---

## Returning to the Official SureFlap Hub

Your flap's learned pet microchips are stored inside the flap itself, so switching back takes under a minute:

1. Unplug or power off the ESP32-C5 (mandatory if it uses the address of the official hub).
2. Plug in your official SureFlap Hub and wait for its ears to turn solid green.
3. Press the pairing/cog button on the flap (or pull and re-insert its batteries) so it re-associates with the official hub.

---

## Protocol Documentation

See [`docs/PROTOCOL.md`](docs/PROTOCOL.md) for the full IEEE 802.15.4 / MiWi handshake, XOR keystream auto-learning math, universal checksum invariant (`XOR(plain[4..L-1]) == 0x2C`), and register map.

## Development

The web pages are in `data/` (HTML, CSS and JavaScript). They are built into the firmware, so an update, USB or OTA, always installs matching pages. `{{NAME}}` markers are replaced by `src/web_ui.c`; the status page reads `/api/status`, and `/api/log` while its debug log is open. That log keeps the latest lines in memory (`src/debug_log.c`); reading it needs no password, so no line may carry a key. A new web file must be listed in both `src/CMakeLists.txt` and `platformio.ini`.

The protocol logic (`src/flap.c`) and the reading of the frames in listening mode (`src/listen.c`) are tested on the host:

```bash
gcc -std=gnu11 -Wall -Wextra -Werror -I src src/flap.c test/test_flap.c -lm -o test_flap && ./test_flap
gcc -std=gnu11 -Wall -Wextra -Werror -I src src/listen.c test/test_listen.c -o test_listen && ./test_listen
```

## Project layout

| Path | Content |
| --- | --- |
| `src/main.c` | entry point: 802.15.4 radio and Wi-Fi |
| `src/flap.c`, `src/flap.h` | protocol decoding and pet state machine, in plain C |
| `src/listen.c`, `src/listen.h` | listening mode: frames of the flap and of another hub told apart, in plain C |
| `src/bridge.c` | MQTT, Home Assistant discovery, time and saved flap state |
| `src/web_ui.c`, `src/captive_dns.c` | web interface, captive portal of the setup network |
| `src/hub_config.c` | configuration stored in flash |
| `src/ota.c` | ArduinoOTA-compatible updates |
| `src/debug_log.c`, `src/status_led.c` | debug log of the status page, status LED |
| `src/secrets.h.example` | optional settings compiled into the firmware |
| `data/` | web interface, embedded in the firmware |
| `test/` | tests of the plain C modules, run on the computer |
| `homeassistant/` | dashboard section and automations, with their installation notes |
| `MQTT_HOME_ASSISTANT.md` | MQTT topics, Home Assistant entities and commands |
| `docs/PROTOCOL.md` | protocol reference |
| `platformio.ini`, `CMakeLists.txt`, `sdkconfig.defaults`, `partitions.csv` | build and flash layout, for PlatformIO and ESP-IDF |

## Credits & License

Protocol register definitions build upon the reverse-engineering work of the [PetHubLocal](https://github.com/plambrechtsen/pethublocal) community. Released under the [MIT License](LICENSE).
