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
- **Status page over HTTPS** with a live clock and telemetry, plus `/api` for
  JSON, and port 80 redirecting to TLS. Self-contained: no CDN, no web fonts,
  no outbound requests, so it works on a network with no route to the
  internet.
- **Plain-text status** over UDP 12345, for diagnosing a headless box with no
  serial console attached.
- **Recovers on its own.** Rebinds its UDP socket when the address changes,
  reconnects dropped WiFi, reboots if the network stays dead or a worker task
  stalls, walks the GPS baud rate if the NMEA stream goes quiet, and brings up
  an `ntp-setup` access point with OTA live if it never joins the network —
  so a bad config never means fetching the board off the wall.
- **Captive portal on that fallback AP.** Join `ntp-setup` and the
  configuration page opens by itself, the way a hotel WiFi sign-in does; every
  DNS lookup is answered with the board's own address. No need to know an IP.

## Web interface

`https://<device>/` serves a live status page; `/config` holds the Wi-Fi
selector, DHCP-or-fixed address settings and the admin password form, behind a
login. Port 80 redirects to HTTPS. `/api` returns the same telemetry as JSON,
and UDP port 12345 answers with a plain-text dump for diagnosing a headless
box with no serial console.

Settings live in NVS, not in the firmware. Network changes are applied as a
trial: if the board cannot get onto the network with the new settings it
restores the previous working set and reboots, so a typo cannot strand it.

**One browser at a time.** A TLS session costs about 44 KB on this chip, which
leaves room for exactly one, so `max_open_sockets` is 1 and must stay there.
Raising it does not buy a second session — it makes the board accept a
connection it cannot serve, retry about 25 times a second, and drop off the
network entirely, NTP included. With one socket two clients simply take turns:
each gets roughly every other poll. Measured with two tabs polling for 150 s,
**149 NTP samples and none lost**. A second tab that gets nothing says so on
the page rather than sitting on dashes. `NOTES.md` has the full account.

**Power it from a USB wall adapter, not a computer.** On a PC's port the board
loses power when the machine sleeps, and opening or closing the COM port
drives the USB control lines wired to `EN`, which can leave the chip parked in
reset — silent and off the network until it is reset again.

Admin passwords are stored as PBKDF2-HMAC-SHA256 (20000 iterations, 16-byte
salt). **Lost the password?** Hold `BOOT` for 5 seconds while the board is
running; that clears it and the sign-in page asks you to set a new one.
Recovery needs physical access on purpose — a remote reset would just be a way
around the login.

## Threat model

The network is what has to hold. The box lives on a LAN and is never exposed
to the internet or port-forwarded.

Physical access is **out of scope by choice**. Secure boot and flash
encryption are off, so anyone holding the board can read the flash — Wi-Fi
password, TLS key and all — and that is an accepted trade for keeping USB
recovery simple.

Given that, the certificate deliberately does *not* put a signing key on the
device: a leaf can only impersonate the board, whereas the CA it is signed by
could have impersonated anything. The CA key stays on the PC that issues it.

The limits worth knowing: OTA authenticates with an MD5 challenge-response and
images are unsigned, so the OTA password is the only gate; the login throttles
wrong guesses by 600 ms but never locks out; and the UDP status port answers
anyone on the LAN with the station's position and uptime.

## Setup

1. `cp credentials.h.example credentials.h` and fill in WiFi, OTA password and
   your static network settings. `credentials.h` is gitignored.
2. `python make_cert.py <device-ip> [hostname ...]` — creates a small CA in
   `../_ntp-ca/` the first time, then issues the device a leaf signed by it.
   Install **`ntp-ca.crt`** as trusted; that is the only file you ever trust,
   and you only do it once. `cert.h` (gitignored; it holds the leaf's private
   key) goes into the build.

   The CA's key stays on your PC and never reaches the device, so the key in
   the board's flash can impersonate nothing but the board. The CA is also
   name-constrained to the names you pass, so it cannot vouch for anything
   else even if it leaks. Pass every name you actually browse to.

   Because the trust anchor is independent of the device's names, changing the
   hostname or IP later just means re-running this and pushing over OTA —
   nothing has to be re-trusted again.
3. Set `BOARD_INDEX` to match your hardware.
4. Flash once over USB, selecting the **`Minimal SPIFFS`** partition scheme —
   the image does not fit the default 1.3 MB app partition. With
   `arduino-cli`:

       arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=min_spiffs .
       arduino-cli upload -p <port> --fqbn esp32:esp32:esp32:PartitionScheme=min_spiffs .

   That scheme keeps two 1.9 MB app slots, so OTA still works; the image uses
   61% of one.
5. Every update after that: `espota.py -i <ip> -p 3232 -a <ota-password> -f firmware.bin`

Settings live in NVS at a fixed offset, so changing the partition scheme on an
already-configured board does not lose the Wi-Fi or admin password.

### Use an EC key, not RSA

`make_cert.py` generates EC P-256 by default, and the `keyUsage` extension
must not include `keyEncipherment` — ECDSA cannot do key transport, and
mbedTLS rejects such a certificate in a way that looks like missing EC
support. Getting this wrong forces a fallback to RSA-2048, where a single
handshake costs this chip **6 seconds**, NTP jitter rises from 5 ms to 155 ms,
and three concurrent clients reboot the board. With EC the same handshake is
1.05 s and NTP is untouched. `NOTES.md` has the measurements.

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
