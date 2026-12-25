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

Each feature below was verified against the flap itself. 🟢 = working and proven on a real flap,
🟡 = implemented but not every case has been exercised in the field yet.

**Working now**

- 🟢 **Full local control, no cloud** — set lock mode (**Unlocked**, **Keep In**, **Keep Out**, **Locked**, **Curfew**) from Home Assistant or the hub's own web page; the flap talks 802.15.4 straight to the ESP32-C5, with no Sure hub and no Sure servers anywhere in the path.
- 🟢 **Home Assistant auto-discovery** — a **SureFlap Cat Flap** device with the battery, the curfew and the lock-mode `select`, plus a device per pet, appears with no HA token and no YAML. Passages and curfew changes arrive as MQTT events you can automate on.
- 🟢 **Pet identification** — reads the flap's chip list (up to 32 places) on connect; every passage is attributed to the right pet by its [microchip number](#passages).
- 🟢 **Passage tracking, both directions** — which pet, in or out, and when, with the flap's own stored timestamps; shown live in the web UI's Recent-activity feed and published to MQTT.
- 🟢 **Unknown-animal detection** — a chip the hub has never seen is reported kept-out, so an unregistered visitor shows up instead of vanishing.
- 🟢 **Curfew that works with the hub offline** — up to four keep-in windows stored **on the flap itself**, written verbatim and confirmed by read-back, enforced by the flap even if the hub, the Wi-Fi or Home Assistant is down. Invalid times are refused with the offending window named, and a status topic reports `saved` / `turned off` / `failed` after every change.
- 🟢 **Manual lock control** — Unlocked / Keep In / Keep Out / Locked / Curfew from the app-side integrations, all three lock states proven live against the real flap.
- 🟢 **Battery and flap health** — battery voltage and percentage, flap clock state and the last event, on the status page, over MQTT and in Home Assistant.
- 🟢 **Firmware updates over the air** — ArduinoOTA-compatible updates from your own network or CI, with the flap's pairings and settings (NVS) preserved across an update.
- 🟢 **Local web interface** — a status page with hero (flap state, battery, last trip, curfew), a Night-curfew panel that shows and edits the flap's real stored schedule, per-pet cards, a Recent-activity feed and a collapsed Advanced & diagnostics block with the radio log; plus a configuration page and a status LED (green connected, orange pairing, blue [listening](#listening), red no-Wi-Fi).
- 🟢 **Takes over from an existing hub** — reuse the previous hub's radio address so the flap keeps talking to "its" hub with no re-pairing, or pair fresh with the ESP32's own address.
- 🟢 **Listening mode** — stay silent and [log the flap's exchanges with another hub](#listening) for analysis.
- 🟢 **Activity records** — the flap's stored passages and curfew history are readable and kept in Home Assistant for stats and history.

**Working, with known limits**

- 🟡 **Per-pet access control** — identities and passages are proven; some per-pet access edits are implemented but not all have been exercised in the field yet.
- 🟡 **Time sync and advanced record commands** — pet add/rename and access edits are implemented or partially exercised; not each one proven end-to-end.
- 🟡 **Multi-window curfew enforcement** — a single window is proven end-to-end on real cats; several overlapping windows are decoded and stored correctly, but multi-window enforcement is inferred from the protocol, not directly observed.

---

## Hardware Required & Compatibility

* Any **ESP32-C5** dev board with 4 MB+ flash (e.g., ESP32-C5-DevKitC-1, ~$7) — chosen because it combines **5 GHz Wi-Fi** and **IEEE 802.15.4** on a single chip. **Tested on:** DFRobot **FireBeetle 2 ESP32-C5** (DFR1222). The status LED drives the WS2812 LED on GPIO27 of the Waveshare ESP32-C5-MINI-KIT and of the ESP32-C5-DevKitC-1; on another board, change `HUB_LED_GPIO` in `src/status_led.h` (`-1` disables it).
* **Flap tested:** **SureFlap Microchip Cat Flap Connect**, both with register-based firmware and with a firmware [using records](#command-key). Leave the physical rotary dial in **Position 1 / Unlocked** so the motorized lock pins respond to wireless commands.
* **Untested (may require register/direction adjustments):** SureFlap Microchip Pet Door Connect (DualScan), Microchip Pet Feeder Connect, and Felaqua Connect.
* An MQTT broker (e.g. the Mosquitto add-on of Home Assistant) and NTP access from your network.

> [!WARNING]
> **Pet Safety & Disclaimer:** This is an independent, reverse-engineered open-source project and is **not affiliated with, endorsed by, or connected to Sure Petcare / SureFlap** (all product names and trademarks belong to their respective owners). Software bugs, RF interference, or power loss could cause a flap to lock a pet inside or outside unexpectedly. Always verify lock behavior thoroughly before relying on it, keep the flap's onboard curfew configured as a fallback, and never rely on this project as the sole safeguard for your pet's welfare.

---

## Quick Start

### 1. Flash the ESP32-C5 over USB

**Pre-built firmware (no toolchain needed):** download [`firmware/sureflap_hub_merged.bin`](firmware/sureflap_hub_merged.bin) from this repository — it is also attached to the [releases page](https://github.com/erasma/unsure-hub/releases) — and write it at address `0x0` with [esptool](https://docs.espressif.com/projects/esptool/en/latest/esp32/index.html):

```bash
pip install esptool
esptool.py --chip esp32c5 --port <your-COM-port> write_flash 0x0 sureflap_hub_merged.bin
```

That one file contains the bootloader, the partition table and the application. The board then starts empty: configure it in step 2. If your hub already runs this firmware and you only want to update it, skip the USB route and use [Wireless updates (OTA)](#wireless-updates-ota) instead.

**Build from source** — with [PlatformIO](https://platformio.org/), from the project folder (on Windows use PowerShell or CMD, not Git Bash):

```bash
pio run -t upload -t monitor
```

Or with ESP-IDF 5.5: `idf.py set-target esp32c5 && idf.py build flash monitor`.

### 2. Configure the Hub

1. Join the open Wi-Fi network **`SureFlap-hub`** (2.4 GHz). A captive portal should open the configuration page; otherwise open **`http://192.168.4.1/`**.
2. Fill in Wi-Fi (a 5 GHz network), country code, MQTT server and credentials, time zone and an **OTA password**, then save. The pets are named on the status page, once the flap has told about them.

Afterwards the hub's page is at **`http://unsure-hub.local/`** (or its IP address): live status, **Configuration** (`/config`) and restart. Configuration and restart are protected by HTTP Basic authentication (user `admin`, password = OTA password). Settings are stored in NVS flash and survive updates.

* **Time zone:** a POSIX TZ string (default `CET-1CEST,M3.5.0,M10.5.0/3`, central Europe; UK: `GMT0BST,M3.5.0/1,M10.5.0`). It must match the flap clock. A flap previously connected to an official hub keeps its clock in UTC: use `UTC0` (times and curfew are then in UTC).

### 3. Connect the Cat Flap

Open **Debug log** on the hub's status page to follow the connection. The radio starts about 10 seconds after the Wi-Fi connection (`started 802.15.4 on ch 15 PAN 0x3421`), then:

| Line | Meaning |
|---|---|
| `beaconreq` | the flap is looking for a hub |
| `assoc`, then `start` | it is joining |
| `online`, every few seconds | it is connected |
| `data` | it sends reports; **Flap session** appears on the status page |

Lock commands stay refused until the hub has verified the session key against the flap clock across an even and an odd hour. [Automatic clock synchronisation](#flap-clock) starts a few hours later. A flap [using records](#command-key) needs its command key instead.

<a id="take-over"></a>

#### Take over from a previous hub

This is the method tested with a flap previously connected to an official hub. The ESP32 uses the radio address of that hub, so once the address is set, **the two must never be powered at the same time**, unless the ESP32 is [listening](#listening).

1. On the status page, press **Start listening**: the ESP32 logs the frames and answers none.
2. Plug in the previous hub and wait until the flap is connected to it (press the flap's settings button if needed).
3. In the **Debug** card, the table of the addresses heard shows the flap and that hub.
4. **Unplug the previous hub.**
5. Press **Use this address** on the line of that hub: the address of this hub is now the one of the previous hub, kept across restarts (**Build it again** goes back to the one built from the MAC of the chip). There is no field for it on the configuration page.
6. Press **Stop listening**.
7. The flap looks for its hub by itself, in bursts about a minute apart.

#### Pair with the ESP32's own address

Unplug any other hub, then press the settings/cog button of the flap (or power-cycle its batteries if it isn't paired to another hub). This path has not been confirmed with the current replies: if it stops at `beaconreq`, use the take-over method.

Seen on a flap using records that was following the address of an official hub (2026-12-09), after **Build it again** gave the hub the address built from its own MAC, with the official hub unplugged and never plugged back:

* The flap did not follow by itself: its frames, sent to the old address, were dropped by the radio, and it sent nothing else for the 9 minutes watched.
* After the button of the flap was pressed, it sent `beaconreq`, `assoc` and `start` and went on checking in every 5 s.
* Its **session and the command key learnt earlier were kept**: the hub does not send the `0e` message with which the official hub opens a session. The memory of the flap was read with that key (the four chips, with their access), after the flap had repeated for a while a record of its lock mode instead of answering, which the log shows as `answer not understood`; the first reading ended 30 minutes after, a second one at once.
* The button of the flap also starts its adding of a pet, which the hub reads as `a pet was added at the flap`.

So the key is tied to the session of the flap, not seen to depend on the radio address; but a new session (batteries, another hub opening one) still needs the key to be captured again in [listening mode](#listening). Going back to the address of the other hub, before the flap re-associates, makes it follow again with the same session.

<a id="listening"></a>

#### Listening mode

**Start listening**, on the status page, turns the ESP32 into an observer of the flap and another hub, for instance to study what this firmware does not send yet.

* Nothing is sent, not even radio acknowledgements, so the other hub may use the same radio address.
* Every hub of the network is heard, whatever its radio address: the **Debug** card lists the addresses (up to 8, the flap included) with what each is, how many frames it sent and when the last one came. **Filter**, or the list **Log of**, limits the log to the frames of one hub and those of the flap addressed to it; listening again, or stopping it, shows them all.
* The debug log shows the frames of both as if they were the ESP32's own: those of the flap as received (`beaconreq`, `assoc`, `start`, `online`, `data`, `ack`, `txcmd-ack`, `resync`), those of the other hub as sent (`txbeacon`, `txassoc`, `txstart`, `txsleep`, `txwake`, `txack`, `txcmd`). `unknown` and `txunknown` are messages the firmware does not name; a frame whose sender cannot be told yet is logged whole, as `raw`.
* Check-ins and the replies sending the flap back to sleep are merged, with a count: only the latest of each is shown.
* The reports of the flap are decoded as usual, so [passages](#passages) are listed and Home Assistant keeps following the pets. Commands to the flap are refused.
* The ESP32 only holds the latest 60 lines. Keep the status page open: it keeps all those it receives, says when some were missed (a browser may slow down a hidden tab), and **Save the log** downloads them. **Clear the log** empties it, on the page and on the ESP32, with the password of the configuration page.
* The mode is kept across restarts and updates. The LED is blue.

Place the ESP32 where it hears both. It shares its radio with Wi-Fi, so a frame can be missed: repeat what you want to capture.

> [!IMPORTANT]
> Start listening **before** plugging in the other hub. If both use the same radio address, unplug the other hub before pressing **Stop listening**, erasing the settings or installing an older firmware, which ignores this mode.

<a id="command-key"></a>

#### Commands of a flap using records

Some flaps take their settings as [records](docs/PROTOCOL.md#records) which the keystream learnt from their reports does not cover. The hub learns the key of such a flap from changes made through another hub:

1. **Start listening**, then plug in the other hub and wait until the flap is connected to it.
2. In its app, change the lock mode, once or twice, ending with the one you want. The log reads `Command key learnt for session …`; wait for it after the **last** change, as another session may start at any time.
3. Unplug the other hub, then **Stop listening**.

**Command key** on the status page then reads `ready`. The status page and Home Assistant can then:

* set the lock modes **Unlocked**, **Keep In**, **Keep Out** and **Locked**. Locked keeps the pets outside from coming in; its value comes from [PetHubLocal](https://github.com/plambrechtsen/pethublocal);
* turn the **curfew** on, with its button on the status page or the `Curfew` lock mode in Home Assistant. This one is applied by the **hub**: it sends **Keep In** and **Unlocked** at the times set next to that button, so it only changes while the hub is powered and hears the flap. A flap [using records](#command-key) can instead keep the schedule **on the flap itself**, so that it holds even offline — see [Curfew](#curfew). A failed change is sent again every minute. Choosing another lock mode ends the curfew; turning it off with the button unlocks the flap;
* set what each pet may do: **Unlocked**, **Indoor only**, **Keep Out** or **Locked**, from a list next to its current access on the status page, or from its list in Home Assistant. They are greyed out until the flap has told where it keeps the chip. **Keep Out** lets the pet go out and keeps it from coming back in; **Locked** keeps it from going through either way. Mind where the pet is when choosing one of them, as it may be shut outside.

The same key reads, in the reports of the flap, the direction of the [passages](#passages) and the battery voltage. The flap seldom gives the latter (once in one night observed), so it may stay empty for a day.

<a id="flap-chips"></a>

**Chips of the flap.** The hub reads the memory of the flap by itself shortly after the flap connects: after a restart, after listening mode, or when the flap comes back after two minutes of silence. It also reads it as soon as the flap reports that a pet was added with its button. **Read the chips of the flap**, on the status page, reads it again at any time. **Remove**, next to the access of a pet, deletes its chip from the memory of the flap as the official hub does (the pet stays configured here, and is added to the flap again with its button); the value it writes was deduced from captures and confirmed on the flap: it reports the removal, and the pet is read again when it is added back with the button of the flap. **Set the time of the flap** sends the command the official hub sends after a change of time zone or curfew: UTC, no time zone. An **offset** field next to the button sends the time moved by that many minutes (to see whether the clock of the flap follows it; send 0 to put it right again). The status page also shows the time the flap writes in its latest report (UTC), read with the command key, to see whether it is right: the command was checked to set it, forwards and backwards.

* The flap sends its places one at a time: a reading takes a few minutes. A lock or access command goes first, and the reading starts again afterwards.
* The pets get the access the flap has for them, and their access lists can be used.
* A chip of no configured pet is **added as a new pet** (`Pet 5`, …) in a free slot, with its Home Assistant entities: name it on the status page. Forgetting a pet ignores its chip: it is no longer added, even after a restart, and is listed under **Ignored chips** on the status page, where naming it adds it back.
* A pet whose chip has left the flap is kept, with its access list greyed out.

Keep in mind:

* The key holds as long as the session of the flap: after its batteries are removed, a new pairing or another hub, capture it again.
* This was worked out with one flap over one afternoon: check at the flap that a command did what you expect.

<a id="curfew-capture"></a>

#### Solving a setting the command key does not reach

The [command key](#command-key) only covers a setting command up to its 25th byte: enough for the
lock mode, a pet's access or the time, but not for settings whose record runs longer. Reaching further needs one capture of such a command kept whole — its
content need not be known in advance, only that the report answering it and its acknowledgement
are captured along with it — which the 60-line log cannot promise: it fills with the check-in
cycle (`online`, `resync`) every few seconds.

**Capture a command**, in the **Listening mode** card, freezes exactly that: a command of the
other hub, the report of the flap answering it, and its acknowledgement, kept whatever happens on
the log around them.

1. **Start listening**, then plug in the other hub and wait until the flap is connected to it.
2. **Arm the capture**.
3. In the other hub's app, send **one** setting that reaches further than the command key, with whatever content you like: it does not need to be chosen in
   advance.
4. The card shows **armed, waiting (…/3 kept)**, then the three frames once all are heard: the
   command, the report, and the acknowledgement, each as hex. **Clear** empties it to try again.
5. Press **Solve**. It reports how far the key now reaches (the setting's own content, from
   a single capture of any content — nothing about the setting sent needs to be guessed) or why it
   could not: a wrong capture (a command and a report of different sessions, say) is refused rather
   than guessed at. The result (`capture.solved` in `/api/status`) is not saved: it is lost, like
   any session key, at the next pairing.
6. Unplug the other hub, then **Stop listening**.

<a id="passages"></a>

#### Pets of a flap sending long reports

Some flaps report their passages in [long reports](docs/PROTOCOL.md#long-reports). The **Passages** section of the status page lists them, newest first; the actions on it are protected by the same password as the configuration.

1. Let the pets go through the flap. The hub finds how to read their chip numbers, and **Pets** on the status page offers each unknown chip with its number: type the name and press **Add this pet**. With the [command key](#command-key), a record without a chip, which follows most passages, tells it at once. Otherwise, to tell which key is right, the hub waits for the passages of two pets whose microchips start with the code of your country (the Wi-Fi country code) or of a manufacturer, or for several passages of one. The records without a chip, once recognised, are left out of the list.
2. With the [command key](#command-key) of the session, the hub reads the direction by itself. A pet which did not go through, such as one only looking through the flap, stays where it was, and the last event reads **did not go out** if the flap read it inside, **did not come in** if outside. Otherwise, on a line matching a passage you saw, choose what the pet did and press **Set**: **It went out**, **It came in**, or for a pet read without going through, **It did not go out** (read inside) or **It did not come in** (read outside). The other values are deduced, and the list is no longer offered.
3. The following passages update the pet's location and the last event, in the web page and in Home Assistant.

A line headed **record 2** (second event of one report) has so far always been a record without a chip. With the command key, the hub leaves them out once the same one has followed two different pets going through; until then they read **Unknown chip**. Should one name a pet, it has its own direction values, which the command key does not reach: tell its direction once too. After a new pairing the pets are recognised again by themselves; only the directions must be told again, or the command key captured again.

**Calibration**, under the list, shows what the hub holds; **Reset the calibration** forgets everything but the pets.
* Every line of the list is also [published over MQTT](MQTT_HOME_ASSISTANT.md#events-and-debug), whether its chip is that of a pet or not.
* Where the direction was told by hand, a pet that only looks through the flap can be reported as going out. [Setting its position](MQTT_HOME_ASSISTANT.md#positions) corrects it.
* The time of a passage is the time the hub received it, so passages kept by the flap while the hub was unreachable get the time of the reconnection.

## Home Assistant and MQTT

With MQTT configured, the hub appears in Home Assistant through MQTT Discovery, as a **SureFlap Cat Flap** device (the lock mode, the curfew, the battery and the last event) and one device per pet, named after it: its location, its name, a location setting and, for a [flap using records](#command-key), its access. Pets are numbered 1 to 8 (the chip slot of a register-based flap), so renaming one keeps its device, entities and history.

On the status page, each pet is named in its row of **Pets**; saving an empty name forgets the pet, with its chip and position, and ignores that chip: reading the flap no longer adds it. When a pet used another door, set its position there with **Inside** / **Outside**, or from Home Assistant.

The topics, the payloads, the entities and the commands are described in [`MQTT_HOME_ASSISTANT.md`](MQTT_HOME_ASSISTANT.md). An example dashboard section and optional automations are in [`homeassistant/`](homeassistant/README.md).

---

## Wireless Updates (OTA)

The firmware speaks the ArduinoOTA protocol (UDP 3232, announced over mDNS). After the first USB installation, from the project folder:

```powershell
$env:OTA_PASSWORD = "the password set on the hub"
pio run -e esp32c5_ota -t upload                              # to unsure-hub.local
pio run -e esp32c5_ota -t upload --upload-port <hub-ip>   # or by IP address
```

* A pre-built application image is also published at [`firmware/sureflap_hub.bin`](firmware/sureflap_hub.bin) (and attached to the [releases page](https://github.com/erasma/unsure-hub/releases)) for any ArduinoOTA-compatible uploader — no toolchain needed.
* Uploads are refused until an OTA password is configured.
* The hub connects back to your computer over TCP: allow Python through the firewall.
* `espota` may report success although the hub rejected the image; an `Unexpected response from device: 'ERROR: ...'` line means the update failed and the previous firmware keeps running.
* A new firmware is rolled back automatically if it restarts before running for 20 seconds with Wi-Fi connected.

---

## Flap Clock

A flap [using records](#command-key), as seen so far, never sends the reports the key of its clock is learnt from: the hub does not set its clock.

For the others, the hub sets the flap clock from NTP time by itself (registers `34` and `35`, local time of the configured time zone):

* after each hub restart,
* once a day, to correct drift,
* at daylight saving time changes,
* when a flap report shows a wrong hour (at most once an hour).

An unattended write with a wrong key would corrupt the clock, and therefore the curfew. The hub only writes once the hourly reports have ruled out every possible hour offset, which takes **up to 9 hours** after pairing. The even/odd check that enables lock commands is weaker: it does not detect even offsets (e.g. a time zone wrong by 2 hours). A later mismatch revokes such a key. The status page shows the synchronisation state.

> [!NOTE]
> The session key is learned by comparing the flap clock with the hub time, so a flap that is **already off by an hour or more** when it pairs (e.g. after a battery change) cannot be synchronised until the two agree.

---

## Curfew

The hub keeps pets in at set times in two ways, and enforces **one at a time** — saving one turns the other off.

**The flap's own curfew.** A flap [using records](#command-key) keeps its schedule **on the flap itself**, in up to four windows (a window may cross midnight; leave a window's times empty to not use it). The **Night curfew** panel on the status page shows what the flap keeps and writes or clears it; in Home Assistant the windows are `text.catflap_own_curfew_window_1` … `_4` (edit, then the *Save* button) with *Clear* to empty them. A write or clear waits for the flap and is **confirmed by a read-back** — the status goes `saving`, `checking`, then `saved HH:MM` or `turned off HH:MM`, or `failed: <reason>` (`sensor.catflap_own_curfew_status`; MQTT `<prefix>/curfew/own/status`). Because the schedule is stored on the flap, **it keeps the pets in by itself even when the hub, the Wi-Fi or Home Assistant is offline**. This was verified on the flap: a pet could not go out inside a written window, and went free again once it was cleared.

**The hub-applied curfew** works on any flap: the hub sends **Keep In** inside a window and **Unlocked** outside, so it only holds while the hub is powered and hears the flap. Set the times next to **Curfew** on the status page (up to four, the extra ones under **Other windows**), or in Home Assistant with `text.catflap_curfew_window_1` … `_4` and the `Curfew` lock mode. It is the fallback for a flap that keeps no curfew of its own, and for times you change ad hoc.

Flaps that are **not** records-mode keep a curfew in their registers `519–523`. Next to **Curfew** on the status page, **Save times** writes them into the flap (registers `520–523`) once the session key is verified — one write per check-in, so about half a minute — and **Enable curfew** also switches the flap's curfew on (register `519`) and chooses the `Curfew` lock mode. The auto-learned key does not cover the whole curfew register, so those times are not read back; whether the flap is locked in comes from its hourly curfew report, once received.

### Known limits

* The flap stores its curfew times in **UTC** and nothing converts them, so in a summer time zone (e.g. `GMT0BST`) a window runs an hour late. Set the time zone to `UTC0`, or allow for the hour.
* Several windows **at the same time** have been stored and read back, but enforcing more than one simultaneously is inferred, not observed.
* Removing the flap's batteries resets its clock and curfew; write the schedule again afterwards (see [Flap Clock](#flap-clock)).

### Recommended setup

1. Set the nightly window on the flap's own curfew and **Save** it — it then holds even if the network or Home Assistant is down.
2. Use `select.catflap_lock_mode` in Home Assistant for ad-hoc overrides (`Keep In` before a vet trip, `Unlocked` to let a pet out briefly).
3. Optionally enable the safety-net automation in [`homeassistant/packages/sureflap_local.yaml`](homeassistant/packages/sureflap_local.yaml) so an accidental manual `Unlocked` reverts to `Curfew` at curfew start.

---

## Troubleshooting

The hub publishes the messages of its protocol decoding on the `sureflap/debug` MQTT topic and prints them on the USB serial console. The **Debug log** of the status page shows them too, with the radio frames.

* **Mistyped Wi-Fi password or can't reach the hub:** after 3 attempts of 90 seconds without Wi-Fi (about 5 minutes), it automatically re-opens the `SureFlap-hub` access point for 5 minutes so you can fix credentials from a phone.
* **Flap won't connect:** make sure the previous hub is unplugged, then read the **Debug log** of the status page:
  * no frame received: bring the ESP32 closer to the flap and press its settings button once (the green light shows the connection mode);
  * only `beaconreq`, or `start` repeated while failed transmissions increase: the flap probably does not hear the replies; bring the ESP32 closer to it.
* **Forgotten OTA password:** erase the flash over USB (`pio run -t erase`, then `pio run -t upload`) and configure the hub again. All settings and the flap state are lost.
* **Factory reset over Wi-Fi:** write `factory reset` in a text file and send it as a file system image with the OTA password: `python espota.py -i <hub address> -a <OTA password> -s -f reset.txt` (`espota.py` is in `.pio/packages/framework-arduinoespressif32/tools`). The hub erases all its settings and the flap state, command key included, then starts as on first use: the `SureFlap-hub` access point.
* **Commands fail asking to capture the key in listening mode:** a flap using records has no command key yet, or has started a new session (batteries, pairing, another hub): [capture its key](#command-key).
* **Lock commands fail with `waiting for key verification`, or the log says `Holding key`:** by design, the hub waits to confirm the flap's clock across an even and an odd hour before enabling writes, so a wrong time zone or drifted clock can never flip a lock mode. Check the time zone setting, that the hub shows the right time, and that the flap clock matched it when pairing.
* **Lock commands confirm in HA, but the physical pins don't move:** make sure the flap's physical rotary dial is in **Position 1 (Unlocked)** — other dial positions override wireless lock commands. Also check battery voltage (below `4.9 V` the motor can stall).
* **Entries work, but exits are never detected:** some Connect units emit `0x61` for both entries and normal-speed exits (`0x40` for peeks, `reg 621` only for fast unchipped exits). Tick **Toggle inside / outside** on the configuration page so `0x61` toggles `inside ↔ outside` while unlocked and forces `in` during Curfew / Keep In / Locked. Use `select.catflap_pet_<slot>_location` for manual corrections.
* **Duplicate `_2` sensors in Home Assistant:** make sure no other bridge publishes to the same broker, remove the stale entities (**Settings → Devices & services → Entities**), and restart the hub.
* **Curfew or clock stopped working after changing batteries:** removing the 4× C-cell batteries resets the flap's internal clock and onboard curfew schedule. [Write the curfew times again](#curfew); see the note under [Flap Clock](#flap-clock) about the clock. A flap using records needs its [command key](#command-key) again.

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

The protocol logic (`src/flap.c`), the records (`src/record.c`) and the reading of the frames in listening mode (`src/listen.c`) are tested on the host:

```bash
gcc -std=gnu11 -Wall -Wextra -Werror -I src src/flap.c src/record.c test/test_flap.c -lm -o test_flap && ./test_flap
gcc -std=gnu11 -Wall -Wextra -Werror -I src src/record.c test/test_record.c -o test_record && ./test_record
gcc -std=gnu11 -Wall -Wextra -Werror -I src src/listen.c test/test_listen.c -o test_listen && ./test_listen
gcc -std=gnu11 -Wall -Wextra -Werror -I src src/capture.c test/test_capture.c -o test_capture && ./test_capture
```

## Project layout

| Path | Content |
| --- | --- |
| `src/main.c` | entry point: 802.15.4 radio and Wi-Fi |
| `src/flap.c`, `src/flap.h` | protocol decoding and pet state machine, in plain C |
| `src/listen.c`, `src/listen.h` | listening mode: frames of the flap and of another hub told apart, in plain C |
| `src/record.c`, `src/record.h` | records of some flaps: setting commands and the key to send them, in plain C |
| `src/bridge.c` | MQTT, Home Assistant discovery, time and saved flap state |
| `src/web_ui.c`, `src/captive_dns.c` | web interface, captive portal of the setup network |
| `src/hub_config.c` | configuration stored in flash |
| `src/ota.c` | ArduinoOTA-compatible updates |
| `src/debug_log.c`, `src/status_led.c` | debug log of the status page, status LED |
| `data/` | web interface, embedded in the firmware |
| `test/` | tests of the plain C modules, run on the computer |
| `homeassistant/` | dashboard section and automations, with their installation notes |
| `MQTT_HOME_ASSISTANT.md` | MQTT topics, Home Assistant entities and commands |
| `docs/PROTOCOL.md` | protocol reference |
| `platformio.ini`, `CMakeLists.txt`, `sdkconfig.defaults`, `partitions.csv` | build and flash layout, for PlatformIO and ESP-IDF |

## Credits & License

Protocol register definitions build upon the reverse-engineering work of the [PetHubLocal](https://github.com/plambrechtsen/pethublocal) community. Released under the [MIT License](LICENSE).
