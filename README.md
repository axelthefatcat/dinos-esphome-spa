# Dino's ESPHome Spa

An ESPHome controller for Balboa-controlled spas. **Version 2 uses its own spa component, written from scratch** (it no longer depends on any other GitHub project), and is built around one idea: **ask once, and the controller makes the spa do it.**

- Set the mode, temperature, jet speed, light, filter times or clock, and the ESP32 keeps sending the command, one at a time, until the spa reports it has changed. You don't have to check in Home Assistant that it was accepted.
- A **Ready At** heat-up planner that learns how fast *your* spa heats, so the spa is ready when you want to get in.
- A one-switch **Clean Cycle** (jet runs, then everything is put back).
- Settable **filter schedules** that the spa is held to.

It runs entirely on the ESP32, so it keeps working if Home Assistant is down, and everything shows up in Home Assistant automatically.

📖 **Write-up of the original planner:** [A Ready At heat-up planner for my Balboa spa with ESPHome](https://www.matthews.casa/ready-at-heat-up-planner-balboa-spa-esphome/) on [Dean's Workbench](https://www.matthews.casa)

> ### Credits
> Version 1 of this repository was built on **[brianfeucht/esphome-balboa-spa](https://github.com/brianfeucht/esphome-balboa-spa)** by Brian Feucht, which itself builds on [Dakoriki/ESPHome-Balboa-Spa](https://github.com/Dakoriki/ESPHome-Balboa-Spa). Those projects showed what the Balboa bus looks like and are well worth a look (star them, and use them if you want a general-purpose component). Version 2 replaces the component with a new one focused on reliable commands, but the groundwork is theirs. Both are BSD 2-Clause licensed.

---

## Contents

- [Why a new component?](#why-a-new-component)
- [What you need](#what-you-need)
- [Installing](#installing)
- [Controls](#controls)
- [Sensors](#sensors)
- [Rest, Ready, High and Low](#rest-ready-high-and-low)
- [Jets and the clean-up cycle](#jets-and-the-clean-up-cycle)
- [Clean Cycle](#clean-cycle)
- [Filter schedule](#filter-schedule)
- [The Ready At planner](#the-ready-at-planner)
- [Priming](#priming)
- [How the commands work](#how-the-commands-work)
- [Protocol notes](#protocol-notes)
- [Using it from Home Assistant](#using-it-from-home-assistant)
- [Known issues and tips](#known-issues-and-tips)
- [Credits and licence](#credits-and-licence)

---

## Why a new component?

The Balboa bus gives a client **one outgoing message each time the spa polls it**, and the spa **never acknowledges** a command. The only proof is the status broadcast it sends about once a second. Rest/Ready, jets and lights are **toggles**, not "set to X". The result with a simple component:

- A second command sent before the first is transmitted **overwrites** it (for example setting the temperature and the mode in the same moment drops one).
- Sending "off" twice **switches the spa back on**.
- A command during priming, or while the spa is busy, is **silently lost**.

This component keeps the **wanted state** and sorts that out itself:

1. A request is **accepted** straight away.
2. At the spa's next poll it sends **one** command, then watches the status broadcast.
3. If nothing changed it retries with back-off (6 s, 12 s, ... up to 60 s), waits while the spa is priming, and gives up after 30 minutes.
4. A toggle is only sent when the spa is **not already** in the wanted state, so repeating a request is safe.
5. Progress is shown in **Command Status**.

Controls show what you **asked for** while a change is on its way, then the spa's real value.

## What you need

- A Balboa spa controller on the RS-485 bus (tested with a TP600/TP400 style panel)
- An ESP32 board wired to the spa's control board via an RS-485 interface. This config uses a **Lolin (WEMOS) S2 Mini** with TX on GPIO38 and RX on GPIO40. Change the `esp32:` and `uart:` sections for your hardware.
- [ESPHome](https://esphome.io) 2026.8 or newer (the ESPHome Builder add-on in Home Assistant is the easiest way)

Wiring is not covered here. Look at the Balboa projects above and their communities.

## Installing

1. Copy **`spa.yaml`** and the whole **`components/hottub_spa`** folder into your ESPHome config folder (keep the folder layout: `components` sits next to `spa.yaml`).
2. Add the values from **`secrets.example.yaml`** to your ESPHome `secrets.yaml`: Wi-Fi name and password, an API encryption key and a fallback hotspot password.
3. Check these in `spa.yaml`:
   - `esp32:` board and `uart:` pins
   - the `timezone` substitution at the top
   - the filter 1 defaults at the top (`filter1_start`, `filter1_duration`)
4. **Validate**, then **Install**.
5. In Home Assistant, accept the newly discovered ESPHome device.

Nothing is downloaded from GitHub at build time: `external_components` points at the local `components` folder.

> This was written without being able to compile or test off the spa. It has been checked against the Balboa manual and a running spa, but treat anything new to you (jet stepping, filter setting, Clean Cycle) as "watch it the first time".

---

## Controls

| Entity | Type | What it does |
|---|---|---|
| **Mode** | select: Rest / Ready | Rest = heats only during filter cycles. Ready = keeps the set temperature. |
| **Set Temperature** | number 10-40 °C, step 0.5 | Target temperature. Low range tops out near 37 °C, high range starts near 26.5 °C; if the spa refuses, Command Status says why. |
| **Jet 1** | select: Off / Low / High | Pump 1. The spa's button is a toggle that steps off, low, high, so the controller steps it until the spa reports the speed you asked for. See [Jets and the clean-up cycle](#jets-and-the-clean-up-cycle). |
| **LED Lights** | switch | The spa light. |
| **Clean Cycle** | switch | Runs the cleaning routine ([below](#clean-cycle)). Turn it off to stop early. |
| **Set Filter 1 Start Time**, **Set Filter 1 Duration** | text, `HH:MM` | The filter 1 schedule you want. The spa is made to match and re-checked every hour. Kept through restarts. |
| **Set Filter 2 Start Time**, **Set Filter 2 Duration** | text, `HH:MM` | Filter 2. Changing either switches filter 2 on. |
| **Disable Filter 2** | button | Switches filter 2 off. |
| **Sync Spa Time** | button | Sets the spa's clock from the ESP32's internet clock. |
| **Clear Reminder** | button | Clears the reminder the spa is showing (like pressing a temperature button on the panel). Press once per reminder if several are due. |
| **Request Fault Log** | button | Re-reads the spa's last fault log entry. |
| **Refresh Temperature** | button | Gets a current water temperature (see [below](#the-fresh-temperature-check)). |
| **Ready At**, **Ready At Schedule** | text + switch | The [heat-up planner](#the-ready-at-planner). |
| **Heat-up Minutes per 0.5°C**, **Cool-down °C per Hour**, **Ready At Margin**, **Back to Rest After** | numbers (config) | Planner settings. |
| **Restart** | button | Restarts the ESP32 (the spa keeps running). |

## Sensors

| Entity | Meaning |
|---|---|
| **Current Temperature**, **Target Temperature** | From the spa's status. The spa only measures the water while a pump runs, so in Rest mode the current value can be old. |
| **Fresh Temperature**, **Fresh Temperature Time** | The last reading taken while the pump was running, and when. |
| **Connected** | The controller is registered on the bus and receiving status. |
| **Heat State**, **Circulation Pump**, **High Range**, **Rest Mode** | Straight from the status. |
| **Clean-up Cycle** | On while the spa's automatic clean-up cycle is running (pump 1 low, by itself). |
| **Command Pending** | On while something you asked for is accepted but not yet confirmed. |
| **Command Status** | Latest progress: `Accepted`, `Sending (try n)`, `Retrying (n)`, `Confirmed`, `Gave up`, `Rejected`, or a reason (priming, range). |
| **Clean Cycle Status** | `STARTED`, `Running - jet run n of 4`, `FINISHED`, `STOPPED`, `JET STILL ON`, `NOT STARTED`. Handy for phone notifications. |
| **Spa Time** | The spa's clock. |
| **Filter 1 Config**, **Filter 2 Config** | The schedule the spa actually has, e.g. `00:30 for 00:15`, or `Off`. |
| **Reminder** | `None`, `Test GFCI`, `Change Water`, `Clean Filter`, `Check Sanitizer`, `Check pH`, `Fault`, or `Unknown (0x..)`. |
| **Fault Message** | The spa's **last logged** fault and its age, e.g. `19: Priming Mode (logged 37 days ago)`. The spa keeps one entry and never clears it, so an old entry is history, not a live fault. |
| **Ready At Status**, **Heating Starts At**, **Heat-up Time Needed**, **Last Heat-up** | Planner output. |
| **Raw Status** | Raw status bytes, for diagnosing. |
| **WiFi Signal dB / Percent** | Diagnostic. |

---

## Rest, Ready, High and Low

| Spa setting | What it does |
|---|---|
| **Ready** | Heats whenever the water drops below the set temperature. Checks the temperature regularly ("polling", about every 30 minutes). |
| **Rest** | Only heats during filter cycles. Saves energy, but the water temperature is only measured while the pump runs. |
| **High range** | The higher range (up to 40 °C / 104 °F). |
| **Low range** | The lower range (up to about 37 °C). The spa keeps a separate set temperature for each range. |

"Rest" doesn't turn the spa off. If your target is above the low range's limit you need High range. Pressing a jet while in Rest starts the spa's own **Ready-in-Rest**: it heats to the set temperature for up to an hour.

## Jets and the clean-up cycle

From the Balboa manual:

- Pump 1 **low** times out after 30 minutes, **high** after 15.
- After any jet use, a **clean-up cycle** starts 30 minutes later and runs pump 1 low for 30 minutes or more. Some spas let you change this under Preferences (`CLN-UP`, 0-4 hours).
- Pump 1 low also runs **by itself** for heating, polling and filter cycles. The panel **cannot** switch that off, and pressing the jet button then only moves it to high.

So if you ask for **Jet 1 Off** while pump 1 low is running by itself, the controller **stops and says so** in Command Status, rather than flipping the pump between low and high. It also gives up after four tries if the pump simply won't switch off.

## Clean Cycle

Turn on **Clean Cycle** after putting the cleaning fluid in. The ESP32:

1. Checks the spa is connected (otherwise `NOT STARTED`).
2. Remembers the current mode and target temperature.
3. Sets Ready mode at 27 °C (the spa must be in low range to hold a target below about 27 °C).
4. If the spa is showing the **Change Water** reminder it is cleared (the water is changed after the cleaning fluid). Other reminders are left alone.
5. Runs Jet 1 on **High** for four runs of **15 min 10 s** (high speed times out after 15 minutes, so each run restarts it): about an hour.
6. Switches the jet off and checks it went off (`JET STILL ON` if not).
7. Restores the previous temperature and mode, then `FINISHED`.

Turning the switch off early stops it and restores the previous settings the same way.

## Filter schedule

**Set Filter 1 Start Time** and **Set Filter 1 Duration** hold the schedule you want. The spa sometimes forgets its filter times, so it is re-checked every hour and set again if it differs. **Filter 1 Config** / **Filter 2 Config** show what the spa really has. Setting any Filter 2 value switches filter 2 on; **Disable Filter 2** switches it off. The defaults come from the `filter1_start` and `filter1_duration` substitutions.

---

## The Ready At planner

### Using it

1. Set **Ready At** to the time you want to get in, 24-hour, e.g. `19:30`.
2. Make sure the target temperature is what you want.
3. Leave the spa in **Rest** and switch **Ready At Schedule** on.

The spa briefly switches to Ready to take a fresh water temperature, works out the start time (shown in **Heating Starts At**), and goes back to Rest. At the start time it switches to Ready and heats. It repeats daily until you switch the schedule off.

### Settings

| Entity | Default | Range | What it does |
|---|---|---|---|
| **Heat-up Minutes per 0.5°C** | 20 min | 5-90 | How long your spa takes to raise the water by half a degree. A starting guess, updated automatically after every heating run of an hour or more. |
| **Cool-down °C per Hour** | 0.3 | 0-2 | How fast the water cools while resting. Used to estimate the temperature between readings. |
| **Ready At Margin** | 15 min | 0-120 | Extra time added to every heat-up, so it is ready a little early rather than late. |
| **Back to Rest After** | 0 h | 0-12 | Hours after the Ready At time to return to Rest. `0` stays in Ready. |

### How it works

**Estimating the water temperature.** In Rest mode the spa only measures the water while the pump runs. The planner remembers the last reading it trusts (pump running, heating, Ready mode, or the reading just changed) and subtracts **Cool-down °C per Hour** for each hour since. With no reading at all it assumes the water is 6 °C short of the target.

**Working out the start time.**

```
half-degrees short = (target - estimated temperature) / 0.5, rounded up
time needed        = half-degrees short x Heat-up Minutes per 0.5°C + Ready At Margin
heating starts at  = Ready At - time needed
```

It recalculates every minute, and immediately when a setting changes. When the time left is no more than the time needed, it switches the spa to Ready.

#### The fresh temperature check

When you switch **Ready At Schedule** on (or press **Refresh Temperature**) with the spa in Rest:

1. It waits until the spa is talking.
2. It switches to **Ready**, which makes the spa run its circulation pump.
3. It waits for the pump, then 60 more seconds so the sensor reads the actual water.
4. It takes that as the trusted reading and goes back to **Rest** (unless it is already time to heat).

If the pump is already running or the spa is heating, the current reading is already fresh and is used straight away.

#### Learning the heat-up rate

Every heating run of 10 minutes or more is recorded in **Last Heat-up**. Runs of 60 minutes or more that raised the water by at least 0.5 °C also update **Heat-up Minutes per 0.5°C**: 70% old value, 30% this run's measurement (limited to 5-90 minutes). Seasonal changes come through over a few runs without one odd run throwing it out. The run in progress survives a restart.

### Status messages

| Ready At Status | Meaning |
|---|---|
| `Off` | The schedule is off. |
| `Waiting for the clock` | No internet time yet (just after boot). |
| `Waiting for the spa` | Not receiving data from the spa. Check wiring and **Connected**. |
| `Set Ready At as HH:MM` | The text isn't a valid 24-hour time. |
| `Checking water temperature…` | The fresh temperature check is running. |
| `Will heat from 16:25` | Planned and waiting. |
| `Heating, ready by 19:30` | Heating has started. |
| `Up to temperature` | Reached the target before the Ready At time. |
| `Enjoy! Back to Rest at 22:30` | Past the Ready At time, with **Back to Rest After** set. |

---

## Priming

After the spa is powered up it primes for about 5 minutes and ignores commands. The controller assumes priming when it reconnects with pump 1 already running, says so in Command Status, and holds commands until it ends, then carries on, so a command issued during priming still happens.

## How the commands work

Each thing you can ask for (mode, temperature, jet, light, filter schedule, clock, clear reminder) is a separate *want*. Rules:

- At most **one** command is sent per spa poll, and not within 4 seconds of the previous one.
- A *want* is judged only against the spa's **status broadcast**; toggles need 5 seconds to show before they are judged.
- Retries back off (6 s per attempt, up to 60 s) and stop after 30 minutes (`Gave up`).
- Commands wait while priming, or if no fresh status has arrived in the last 4 seconds.
- Entering the same request twice does nothing the second time.

## Protocol notes

- Frame: `7E <len> <dest> <src> <type> <data...> <crc> 7E`. `len` counts the length byte, addressing, type, data and crc. CRC-8, polynomial 0x07, initial value 0x02, final xor 0x02.
- Registration: the spa asks `FE BF 00` for new clients; we answer `FE BF 01 02 <hash>`; it assigns a channel `FE BF 02 <chan> <hash>`; we acknowledge `<chan> BF 03`. If the spa stops polling us for 10 s, or another client answers on our channel, we register again.
- Each poll `<chan> BF 06` ("clear to send") is answered with one message, or `<chan> BF 07` (nothing to send).
- Messages we send: `0x20` set temperature (half degrees C), `0x21` set time, `0x23` set filter times, `0x11 <item>` toggle (`0x51` rest/ready, `0x04` jet 1, `0x11` light, `0x03` clear reminder), `0x22` read requests (fault log `20 FF 00`, filter settings `01 00 00`).
- Status `FF AF 13`: target temperature byte 25, current temperature byte 7 (`0xFF` = unknown), rest mode byte 10, heating bit 4 of byte 15, high range bit 2 of byte 15, jet 1 bits 0-1 of byte 16, circulation bit 1 of byte 18, light byte 19 == `0x03`, clean-up cycle byte 24 low nibble `0x0C`, reminder byte 6.
- A reading that jumps more than 5 °C is ignored until it has held for a minute.

## Using it from Home Assistant

Every entity appears on the device page under Settings > Devices & services > ESPHome. With `friendly_name: "Spa"` they look like `select.spa_mode`, `number.spa_set_temperature`, `select.spa_jet_1`, `switch.spa_clean_cycle` and so on.

Ask once, no retry loops needed:

```yaml
actions:
  - action: select.select_option
    target:
      entity_id: select.spa_mode
    data:
      option: Ready
  - action: number.set_value
    target:
      entity_id: number.spa_set_temperature
    data:
      value: 38
```

If you need to know it has finished, wait for `binary_sensor.spa_command_pending` to turn off.

Phone notification when the clean cycle ends:

```yaml
automation:
  - alias: "Spa clean cycle finished"
    triggers:
      - trigger: state
        entity_id: sensor.spa_clean_cycle_status
    conditions:
      - condition: template
        value_template: "{{ trigger.to_state.state.startswith(('FINISHED', 'JET STILL ON')) }}"
    actions:
      - action: notify.mobile_app_your_phone
        data:
          message: "{{ trigger.to_state.state }}"
```

If other automations switch the spa between Rest and Ready, use those or the Ready At planner, not both, or they may undo each other.

## Known issues and tips

- **Temperature shows as unknown.** In Rest mode the spa doesn't report a temperature until its pump has run. Switch to Ready or use **Refresh Temperature**.
- **Jet won't turn off.** If it is the spa's own clean-up cycle, heating or polling, it can't be switched off from the panel; Command Status says so and it stops by itself.
- **The Fault Message is old.** The spa keeps only its last fault and never clears it. Check the age shown.
- **Temperature units.** The planner works in 0.5 steps of °C. This component assumes the spa is set to **Celsius**.
- **A rewrite, so test it.** Everything here is new in version 2. Try each control once while you are watching the spa.

## Credits and licence

- **[esphome-balboa-spa](https://github.com/brianfeucht/esphome-balboa-spa)** by Brian Feucht and **[ESPHome-Balboa-Spa](https://github.com/Dakoriki/ESPHome-Balboa-Spa)** by Dakoriki: the earlier projects whose work on the Balboa bus this builds on.
- The Balboa TP600 / TP400 user guide, for the jet, clean-up, Ready-in-Rest and reminder behaviour described above.
- **[ESPHome](https://esphome.io)** and **[Home Assistant](https://www.home-assistant.io)**.

This configuration, component and documentation are by Dean Matthews and released under the [BSD 2-Clause licence](LICENSE).

Not affiliated with or endorsed by Balboa Water Group. "Balboa" is used only to describe compatible equipment. You are controlling a heater and pumps: use this at your own risk and keep an eye on it when you first set it up.

## More from Dean's Workbench

- **Website:** [www.matthews.casa](https://www.matthews.casa): articles on Home Assistant, automation, PowerShell and music
- **Other projects:** [echo-home-stream](https://github.com/axelthefatcat/echo-home-stream) (play your own audio stream on Amazon Echo) and [dinos-discogs-tagger](https://github.com/axelthefatcat/dinos-discogs-tagger) (fix music tags with PowerShell)
