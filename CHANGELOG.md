# Changelog

## Unreleased

- **Two nodes with the same name** (`esphome: name:`, which the master tells
  nodes apart by): the master now keeps using the one it has and ignores the
  other (until the first stops answering for 20 s), with a warning in the log
  every 10 min and "(name also used by <address>)" in "Nodes". Before, the
  two took turns as "restarted" and neither worked well, while "Nodes" showed
  one node as fine. The other one counts as a second ESP only once it answers
  the master's challenge, so an old message sent again can't cause the
  warning. A node that gets another address is still taken: at once if it
  didn't restart, otherwise once the old address has been silent for 20 s.
- **"node ... ignored: at most 7 nodes"** is logged once every 10 min instead
  of with every message of the extra node (every few seconds).
- **A node that starts after the master** (or restarts): radiators not heard
  since the master's boot are polled again once it is ready, also through it
  (once per boot of the node, not when it comes back from a Wi-Fi gap).
  Before, a radiator only a node hears could wait for its own next report (up
  to 4 min) when the master booted 20 s or more before the node.
- **"Nodes"** ends with "+N more" when the nodes don't all fit in 255
  characters (long names); before, the last ones were left out silently.

## 1.1.0 (2026-12-10)

- **Boost preset.** Preset boost in Home Assistant heats to a temperature for
  a time, in any mode, then the mode before comes back. It uses the radiator's
  own timer, so the radiator shows it too. New per radiator: "Boost
  temperature" and "Boost duration" numbers, and the YAML options `boost`
  (default 22 °C / 72 °F) and `boost_time` (default 60min, 5min to 24h). A
  timer set on the radiator now also shows as preset boost (before: no
  preset), and "Schedule status" says "boost …" instead of "timer …". Changing
  only the target temperature during a boost changes that boost's
  temperature.
- **Open window sensor** per radiator: on while the radiator's own open-window
  detection is on (frost protection by itself until the radiator ends it). A
  change made meanwhile is no longer polled for 90 s: it is taken when the
  detection ends. A radiator's first report during a detection isn't taken as
  its mode.
- **Optional "Poll radiators" button** (`poll:` under `clevertouch_radio:`):
  every radiator with a radio ID reports at once.
- **Poll interval** ("Poll interval" number, `poll_interval:` in the YAML; off
  by default): a radiator that hasn't reported for 60-240 s is polled. At most
  one poll every 4 s in all, so the polls stay under 0.5 % airtime.
- **Radio nodes.** Extra ESP32s with a CC1101 for radiators the main ESP
  doesn't hear well: with `nodes:` on the master and `node:` on each node (the
  same key), a node forwards every packet it hears to the master and transmits
  what the master sends; the master transmits to each radiator via the radio
  that hears it best, and drops a node that stops answering. Nodes need no
  radiator configuration. Answers via a node are timed in the node's own clock
  (offset and round trip from the master's pings). The messages are signed
  with the key (HMAC-SHA256), and a recorded message is not accepted again,
  also not after a restart. The master and the nodes need `wifi:` or
  `ethernet:`. New: `example/radio-node.yaml`, "Nodes" on the master and
  "Radio path" per radiator.
- **Listen-only install:** `radiators:` can be left out (or empty). The ESP
  then never transmits; devices heard are logged and listed, e.g. to send a
  log of a device that isn't supported yet.
- **Radiators that leave out the `0a 47` tag** at the end of their reports
  are now answered (seen at a user's: "report not in the known layout, not
  answered", with the same tags otherwise).
- **Fixed: radiators with names that differ only in the last character**
  ("Bedroom 1", "Bedroom 2") could overwrite each other's stored settings, so
  that after a restart a schedule, temperature offset, energy total or
  temporary change was gone; with some names (1 and 4, for example) also the
  temperatures, and the pairing if `radio_id` isn't in the YAML. Each setting
  now has its own place in flash. What 1.0.x stored is taken over at the first
  start; with such names, check the schedules and offsets once after updating.
- **After a restart,** radiators paired to another controller ID than the
  ESP's own (to an earlier ESP, for example) are polled with the right ID at
  once: the ID is now stored per radiator. Before, they ignored those polls and
  showed no values until their own next report, up to 4 minutes later. The
  first restart after the update still works the old way.
- **868.30 MHz** in the example: that's where the radiators are. The E3 sets
  868.30 MHz and then retunes to 868.35 MHz on its own hardware, which 1.0
  copied. Nothing changes for an ESP that keeps `frequency: 868.35MHz`; one
  that changes to 868.30 keeps its calibrated tuning (the correction moves by
  50 kHz). The suggested frequencies to try when nothing is heard are now
  around 868.30 MHz.
- README: how to help with Watts Vision and other devices, and which systems
  use this protocol. PROTOCOL.md: the frequency, the device type in the IDs,
  the open-window bits, and what is now known about Watts Vision.

## 1.0.1 (2026-11-28)

- Pairing on a fresh install: the controller ID made from the MAC address is
  now `F14F` + the MAC's last two bytes, in the E3's range. Radiators ignored
  the beacon from 1.0.0's `F1` + three MAC bytes, so pairing without an E3 to
  learn from never worked. A 1.0.0 ID stored by a pairing attempt is dropped.
- Pairing on a fresh install: the frequency is now calibrated from any
  radiator heard, not only from ones already paired to this ESP, so the
  pairing beacon goes out on the radiators' frequency instead of at the
  module's own offset (46 kHz in the test).
  While pairing, the first calibration needs only one packet: the frame a
  radiator sends on entering pairing mode, in a house where nothing else
  transmits.
- Pairing on a fresh install after 10 quiet minutes: the frequency scan
  (after 10 min without a valid packet) no longer runs while no radiator has a
  radio ID, nor while pairing. Without an E3, silence is normal before the
  first pairing, and the scan had tuned the ESP away from the radiator by the
  time it was put into pairing mode. Pairing during a scan returns to the
  stored correction first.
- The frequency correction is now added to the `frequency:` of the `cc1101:`
  block instead of a fixed 868.35 MHz, so a module too far off to hear any
  radiator before its first calibration can be helped by trying other values
  (README: "If the radiator never shows up"). A calibrated ESP stays on the
  frequency where it found the radiators when `frequency:` changes later. A
  value not near 868.35 MHz is ignored, with a warning.
- A radiator entering pairing mode no longer looks like another controller
  answering it. A paired radiator then sends one acknowledgement to its
  controller, and the ESP, which hadn't answered, went to "E3 active
  (monitoring)" and refused to pair for 5 min. An acknowledgement the ESP didn't
  cause now counts only shortly after a report, or when the report that
  confirms an answer follows it, and never while pairing.
- A radiator not heard since boot or for 20 min (switched off, out of range, or
  paired to another ID) is no longer polled once a second for 90 s after every
  boot and change; its next report is answered with the change.
- Nothing is sent before the stored frequency correction is in (30 s after
  boot). With `listen_after_boot` below that, the first polls went out at the
  module's own offset, where the radiators didn't hear them.
- "Unconfigured devices heard" drops a radiator as soon as it is paired; the
  frame it sent on entering pairing mode kept it listed for 30 min.
- "Controller status" says when the CC1101 isn't working (wiring), instead of
  "controlling", and "starting" in the first 30 s after boot, while nothing is
  sent yet.
- The start-up log shows the controller ID in use and where it came from,
  instead of "00000000 (learned)" before the first pairing.

## 1.0.0 (2026-11-25)

First public release. Controls CleverTouch (Touch E3) radiators without the E3:

- Climate entity per radiator (off / heat with comfort, eco and away presets /
  auto with a week schedule), room temperature, heating power, energy, radio
  signal, front panel limit, preset temperatures as numbers.
- Week schedule kept and run on the ESP, also without Home Assistant or
  Wi-Fi; editable as day texts or with a Home Assistant Schedule helper
  (blueprint). Temporary changes in auto last until the next switch point; a
  timer set on the radiator for its time.
- Works with radiators paired to an E3 (no re-pairing), and pairs new ones.
- Listens before it transmits: never while an E3 is active (heard itself, or
  noticed by a radiator acknowledging an answer the ESP didn't send); takes
  over the E3's state when it goes away.
- Several ESPs can each control their own set of radiators: another
  controller only counts when it talks to one of this ESP's radiators.
- Frequency calibration for CC1101 modules' crystal offsets, from the
  radiators' packets only.
- `listen_after_boot` (default 5 min; `0s` without an E3) and `ignore:` (device
  IDs not to list as unconfigured).
- `control_radiators: DEFAULT_ON / DEFAULT_OFF`: the "Control radiators" switch
  right after the first flash; afterwards it remembers its last state.
- Temperature offset per radiator (the E3's "offset"), taken over from an E3.
- Optional min/max temperature per radiator.
- `panels: 2` for double-panel radiators: energy under a front panel limit
  counted as 40 % front panel (limited) + 60 % back panel (an estimate from
  the radiator manual, not verified), and a "Sequential control" switch (front
  panel first, back panel as a boost).
- Pairing switch for every radiator (pairing again), which refuses a radiator
  configured with another ID or under another name.
- "Reporting" sensor per radiator: off after 20 minutes without a report.
- `temperature_unit: F`: the YAML temperatures, schedule texts, "Schedule
  status", temperature numbers (in whole °F) and room sensor in Fahrenheit.
- 12-hour times: `7:00AM` / `6:15PM` always accepted in schedules;
  `time_format: 12h` shows them that way in the texts and "Schedule status"
  (the blueprint has a matching "Time format" input).
- "Controller ID" sensor: the ID used for pairing and where it came from
  (YAML, learned from the radiators, or made from the MAC).
- "Unconfigured devices heard" lists unknown radiators and other devices, and
  frames from unknown devices are logged in readable form, for adding support.
- Energy survives restarts: written to flash after 10 Wh or 10 minutes and
  before a planned restart (a power cut can lose up to that much).
- Radiator reports in an unknown layout are logged and never answered.
- Tests of the schedule parser, units and radio frame helpers (C++) and of the
  YAML validation (Python), run by GitHub Actions together with a formatting
  check and builds of the configs.
