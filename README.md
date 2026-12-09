# gps-stratum1-ntp

A GPS-disciplined stratum-1 NTP server on an ESP32 and a u-blox NEO-6M.
Serves NTP on UDP 123, a live status page over HTTP, and takes firmware
updates over the air.

Measured against `time.google.com` and `pool.ntp.org` at the same moment:

```
this server      stratum=1 prec=-20 refid=GPS  offset=-0.001s
time.google.com  stratum=1 prec=-20 refid=GOOG offset=+0.000s
pool.ntp.org  stratum=1 prec=-25 refid=GPS  offset=+0.000s
```

The residual is at the floor of the measurement method — WiFi round-trips of
11–24 ms make the midpoint estimate good to only a few ms.

## Hardware

- An ESP32 dev board. `BOARD_INDEX` selects between a plain WiFi-only board,
  a LilyGo T-Internet-POE and a WT32-ETH01.
- A u-blox NEO-6M module with its 1PPS output accessible.

### Wiring (WiFi-only board)

| GPS module | ESP32 |
|---|---|
| TX | GPIO15 |
| RX | GPIO4 |
| 1PPS — NEO-6M pin 3, `TIMEPULSE` | GPIO27 |
| VCC | 3V3 |
| GND | GND |

**Both data wires matter.** TX alone will appear to work, but without RX the
module cannot be configured, and a NEO-6M shipped at ~5 Hz with six NMEA
sentence types produces ~1100 B/s into a 960 B/s link. Its own output queue
then runs permanently full, sentences arrive several seconds stale, and no
amount of buffering on the ESP32 can recover time that was already old on
arrival. The firmware fixes this at boot by dropping the module to 1 Hz and
moving the link to 115200 baud — but only if RX is connected.

1PPS is what takes this from ~100 ms to microseconds. Without it the server
honestly reports stratum 2 rather than claiming to be a primary reference.

## What it does

- **Honest about itself.** Stratum 1 only with a qualified 1PPS lock; stratum 2
  on NMEA timing alone; stratum 16 with `LI=3` when unsynchronised, so clients
  ignore it rather than trusting a clock that is wrong. Root dispersion
  reflects real uncertainty, including a penalty when the GPS link is
  saturated or there is no position fix.
- **Configures the GPS at boot** — 1 Hz, GGA + RMC + GSV, 115200 baud, sent as
  u-blox UBX (and MTK `$PMTK` for other modules). RAM-only: a power cycle
  returns the module to its factory state and the firmware reconfigures it.
  Nothing is written to the module's EEPROM.
- **OTA updates.** Flash once over USB; everything after that goes over WiFi.
- **Status page** on HTTP 80 with a live clock and telemetry, plus `/api` for
  JSON. Self-contained: no CDN, no web fonts, no outbound requests.
- **Plain-text status** over UDP 12345, for diagnosing a headless box with no
  serial console attached.
- **Recovers on its own.** Rebinds its UDP socket when the address changes,
  reconnects dropped WiFi, reboots if the network stays dead or a worker task
  stalls, walks the GPS baud rate if the NMEA stream goes quiet, and brings up
  an `ntp-rescue` access point with OTA live if it never joins the network —
  so a bad config never means fetching the board off the wall.

## Setup

1. `cp credentials.h.example credentials.h` and fill in WiFi, OTA password and
   your static network settings. `credentials.h` is gitignored.
2. Set `BOARD_INDEX` to match your hardware.
3. Flash once over USB with the Arduino IDE or `arduino-cli`.
4. Every update after that: `espota.py -i <ip> -p 3232 -a <ota-password> -f firmware.bin`

Requires the ESP32 Arduino core and the TinyGPSPlus library.

## Timing design

The NTP responder runs on core 1 at a higher priority than everything else;
GPS parsing sits on core 0, and the web UI is the lowest-priority task in the
system. Measured with three threads hammering both HTTP endpoints:

```
idle          : n=10  mean=-0.0042s  spread=6.6ms
under web load: n=10  mean=-0.0038s  spread=4.8ms
```

No measurable effect on NTP timing.

The 1PPS interrupt only latches `micros()`; nothing ever blocks waiting for an
edge. Edges are qualified on their interval (900–1100 ms) before being accepted
as a UTC second boundary, so a bouncing line or a 5 Hz pulse cannot be mistaken
for one.

`NOTES.md` is the engineering log: what was wrong, what was measured, and
several wrong turns taken on the way.
