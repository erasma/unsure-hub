# Unsure Hub — MQTT / Home Assistant

The hub publishes the state of the cat flap through MQTT and creates the Home Assistant entities with MQTT Discovery, in a **SureFlap Cat Flap** device. No Home Assistant token or YAML is needed.

Everything below is relative to the topic prefix, `sureflap` by default (**Topic prefix** on the configuration page).

## Contents

1. [Topics](#topics)
2. [State messages](#state-messages)
3. [Events and debug](#events-and-debug)
4. [Home Assistant entities](#home-assistant-entities)
5. [Lock mode commands](#lock-mode-commands)
6. [Pet commands](#pet-commands)

## Topics

| Topic | Direction | Content |
|---|---|---|
| `<prefix>/status` | published, retained | `online` / `offline` (also the MQTT last will) |
| `<prefix>/lock_mode/state`, `…/attrs` | published, retained | lock mode of the flap |
| `<prefix>/curfew/state`, `…/attrs` | published, retained | curfew |
| `<prefix>/battery/state`, `…/attrs` | published, retained | battery of the flap |
| `<prefix>/last_event/state`, `…/attrs` | published, retained | last passage |
| `<prefix>/pet/<slot>/state`, `…/attrs` | published, retained | location of a pet, `<slot>` = 1–8 |
| `<prefix>/pet/<slot>/name` | published, retained | name of a pet |
| `<prefix>/event` | published, not retained | each passage of a pet |
| `<prefix>/passage` | published, not retained | each record of a long report |
| `<prefix>/command_failed` | published, not retained | a lock command that failed |
| `<prefix>/debug` | published, not retained | messages of the protocol decoding, as text |
| `<prefix>/lock_mode/set` | command | set the lock mode |
| `<prefix>/pet/<slot>/flip` | command | toggle the location of a pet |
| `<prefix>/pet/<slot>/location/set` | command | set the location of a pet |
| `<prefix>/pet/<slot>/name/set` | command | rename a pet |

Retained commands are ignored, so that an old message never changes the lock long after it was sent.

The hub publishes the discovery messages and the states when it connects to the broker, and again when Home Assistant announces `online` on `<discovery prefix>/status`. The states are also republished every 5 minutes.

## State messages

Each `state` topic holds a plain value, and the matching `attrs` topic a JSON object. Except for the lock mode, a value is only published once the hub knows it.

| Topic | State | Main attributes |
|---|---|---|
| `lock_mode` | `Unlocked`, `Keep In`, `Keep Out`, `Locked` or `Curfew` (`Unknown` before the first report) | `command_status`, `curfew_schedule` |
| `curfew` | `locked` / `open` | `lock_time`, `unlock_time`, `until` or `locks_at`, `flap_curfew_state`, `detail` |
| `battery` | voltage in V | `battery_pct`, `adc`, `flap_clock`, `updated` |
| `last_event` | text such as `Luna in · 18:22` | `pet`, `slot`, `direction`, `flap_time`, `inferred`, `time` |
| `pet/<slot>` | `inside` / `outside` | `slot`, `since`, `inferred` |

## Events and debug

`<prefix>/event` is sent for every passage of a pet, with the fields of the last event; `slot` is `0` and `pet` is `unknown` when the hub cannot tell which one:

```json
{"pet":"Luna","slot":1,"direction":"in","flap_time":"18:22","inferred":false,"time":"18:22:47"}
```

`direction` is `in`, `out`, `tried to go out` or `looked in`.

`<prefix>/passage` follows the list of the status page, for the flaps sending [long reports](README.md#passages): every line is published, whether it is named or not:

```json
{"id":12,"time":"18:22:47","record":1,"chip":"0123456789ab","code":"d15d","slot":1,"pet":"Luna","direction":"in","ignored":false,"chip_number":"250268500000001"}
```

`slot` is `0`, and `pet`, `direction` or `chip_number` are `null`, while they are unknown; a record without a chip, or marked as not a pet, has `ignored` set. The first passage after a pairing is published before the chip can be read. Filter on `pet` and `direction` in your automations.

`<prefix>/command_failed` gives the `target` mode, the `reason`, the `actual_lock_mode` and the `time`.

`<prefix>/debug` repeats the messages of the protocol decoding, which the hub also prints on the USB serial console.

## Home Assistant entities

| Entity | Role |
|---|---|
| `select.catflap_lock_mode` | sets the lock mode |
| `sensor.catflap_lock_mode` | lock mode reported by the flap |
| `sensor.catflap_curfew` | curfew state |
| `sensor.catflap_battery` | battery voltage |
| `sensor.catflap_last_event` | last passage |

**Pets** are numbered 1 to 8 (the chip slot of a register-based flap), so renaming one keeps its entities and history:

| Entity | Role |
|---|---|
| `sensor.catflap_pet_1` | location (`inside` / `outside`) |
| `button.catflap_pet_1_flip` | manual inside / outside correction |
| `text.catflap_pet_1_name` | the pet name (device page, *Configuration* section) |
| `select.catflap_pet_1_location` | sets the location to `inside` or `outside` |

An example dashboard section and optional automations are in [`homeassistant/`](homeassistant/README.md).

## Lock mode commands

Publish `Unlocked`, `Keep In`, `Keep Out`, `Locked` or `Curfew` to `<prefix>/lock_mode/set`, or use `select.catflap_lock_mode`. Commands are refused until the hub has [verified the session key](README.md#flap-clock), and in [listening mode](README.md#listening); a refused or unanswered command is reported on `<prefix>/command_failed`.

## Pet commands

<a id="positions"></a>**Positions:** when a pet used another door, set its position with **Pet positions** on the configuration page (applied at once, without a restart), with its `select` entity, or by publishing `inside` or `outside`, not retained, to `<prefix>/pet/<slot>/location/set`:

```yaml
action: mqtt.publish
data:
  topic: sureflap/pet/1/location/set
  payload: inside
```

Any message published to `<prefix>/pet/<slot>/flip`, which `button.catflap_pet_<slot>_flip` does, toggles the location.

**Names:** edit the text entity, or publish the name to `<prefix>/pet/<slot>/name/set`. The hub saves it and updates the entity names, the last event and the web page. A pet the flap reports without a name appears as `Pet <slot>`, ready to be named. Clearing a name removes the entities of a pet the flap has never reported. A name you override in the Home Assistant entity settings takes precedence over the hub's.
