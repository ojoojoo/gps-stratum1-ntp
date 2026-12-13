# What was wrong, and what changed

Measured against the running board at `192.0.2.10` on 2026-12-08:

```
LI=0 mode=4 stratum=1 refid='LOCL' rtt=162ms offset=-3.739s
LI=0 mode=4 stratum=1 refid='LOCL' rtt= 99ms offset=-4.058s
LI=0 mode=4 stratum=1 refid='LOCL' rtt=213ms offset=-5.315s
LI=0 mode=4 stratum=1 refid='LOCL' rtt=192ms offset=-5.519s
```

It advertises itself as a synchronised stratum-1 server while being 4–5 s wrong
and drifting a further ~0.3 s per second. Only UDP/123 is open; ports 3232, 80,
8266 and the rest are closed, so there was no OTA path of any kind.

## Root causes

**1. Board config cycled on every boot (the big one).**
`selectBoardConfig()` read a counter from EEPROM and advanced it each boot:

```cpp
int lastTested = EEPROM.read(0);
int currentBoard = (lastTested + 1) % numBoards;
```

Three profiles, so each reboot came up as a *different* board — wrong PHY
address, wrong clock mode, wrong power pin, wrong GPS and PPS pins. Two boots
out of three the hardware config did not match the actual board. That alone
explains a server that "sometimes just isn't there".
Now: one explicit `#define BOARD_INDEX`, no EEPROM, no cycling.

**2. Static IP was never applied to Ethernet.**
`local_IP` was only passed to `WiFi.config()`. The Ethernet path relied on DHCP,
so the address was whatever the lease gave — or nothing, after which it fell
back to WiFi. Now `ETH.config()` is called too.

**3. Blocking spin on PPS, on the same core as the NTP responder.**

```cpp
if (PPSavailable) { while (!PPSsignal) {} PPSsignal = false; }
```

No timeout, no yield. If PPS stopped (lost fix, unplugged antenna) this never
returned. Both `gpsTask` and `ntpTask` were pinned to core 0, so a stalled GPS
task took NTP serving down with it. Now the ISR only latches `micros()`, nothing
ever spins, GPS stays on core 0 and NTP moves to core 1.

**4. GPS UART buffer overflowed constantly — this is the 4-second error.**
NMEA at 9600 baud is ~960 bytes/s into a 256-byte default RX buffer. While the
GPS task sat in the PPS spin the buffer overran, so `gps.time` reflected a
sentence from seconds earlier. `settimeofday()` then wrote that stale value, over
and over, dragging the clock progressively backwards — exactly the growing
negative offset measured above. Now: `setRxBufferSize(2048)`, the UART is drained
every 2 ms, and a reading is only used if it demonstrably predates the PPS edge
it is being keyed to.

**5. It lied about being synchronised.**
`responseBuffer[0] = 0x24` (LI=0) and `stratum = 1` were hardcoded, regardless of
whether GPS had ever produced a fix. Clients therefore trusted a badly wrong
clock instead of ignoring it. chrony and ntpd mark a server like this a
falseticker and drop it — which is very likely what "not available" looked like
from the client side. Now LI=3 / stratum=16 / refid `INIT` whenever GPS has been
quiet for more than 60 s, and `GPS` / stratum 1 when genuinely locked.

**6. `+1` second added unconditionally.**
`mktime(&timeinfo) + 1` is correct only when the result is keyed to the following
PPS edge. With no PPS the clock simply ran a second fast. Now the `+1` applies
only on the PPS path.

**7. `mktime()` depends on `TZ`.**
Unset on ESP32 it happens to mean UTC, but it is a silent whole-hour bug waiting
to happen. Replaced with an explicit civil-date-to-epoch conversion.

**8. WiFi modem sleep left on.**
LAN round-trips to this board were 65–210 ms instead of under 5 ms, and UDP
requests were being dropped outright. `WiFi.setSleep(false)` fixes both.

**9. No recovery from anything.**
`loop()` was empty. One link drop or WiFi hiccup and the board was gone until
power-cycled. The UDP socket was bound once at boot and never rebound — an ESP32
socket bound to a stale address stops receiving after a reconnect, leaving a
board that pings but answers no NTP. Now `loop()` supervises the link once a
second, rebinds UDP on any address change, retries WiFi, falls back from a dead
Ethernet link, reboots after 5 minutes with no network, and reboots if either
worker task stops making progress for 30 s.

**10. 100 ms polling on the NTP socket.**
`vTaskDelay(pdMS_TO_TICKS(100))` put up to 100 ms of error and jitter into every
reply on its own, and the receive timestamp was taken at processing time rather
than arrival. Now 1 ms, and the arrival time is captured first thing.

Also removed: the unused `gpsMutex`, the EEPROM write on every boot (needless
flash wear), and the level-sampling PPS probe that false-positives on a floating
pin. Added: `ArduinoOTA` with a password, tasks quiesced during an OTA push.

---

# Live findings after flashing (2026-12-08)

Flashed over USB on the serial port, then four further builds pushed over OTA with no
cable. Board is a plain ESP32, WiFi only, `BOARD_INDEX 2`.

## Confirmed fixed

| | before | after |
|---|---|---|
| LAN ping | 65–210 ms | **2–5 ms** |
| clock behaviour | sliding ~0.3 s/s backwards | **stable** |
| refid | `LOCL` | `GPS` |
| OTA | none | **working** |
| board config per boot | rotated through 3 | pinned |

## Correction to the earlier diagnosis

I first attributed the whole error to the ESP32's 256-byte UART buffer
overflowing. That was only half right. Enlarging the buffer and draining it
every 2 ms stopped the error from *growing*, but a steady ~5 s offset remained.

The measured cause, from the diagnostic build:

```
DIAG: gps=961 B/s (ceiling 960)  sentences: GPRMC GPVTG GPTXT GPGSV GPGGA
DIAG: last=$GPRMC,191016.30,A,<lat>,N,<lon>,E,1.796,,081226,,,A*75
```

- `961 B/s` against a 960 B/s ceiling: the 9600-baud link is **100% saturated**.
- `191016.30` — the `.30` fractional second shows the module is emitting at
  ~5 Hz, not 1 Hz, with five sentence types enabled.
- Corrupted sentence tags appeared in the stream (`$hj?`, `K?4`, `6/K`),
  i.e. bytes being dropped mid-sentence.

So the module's own output queue is permanently backed up and its sentences
arrive several seconds stale. No amount of work on the ESP32 side can fix that;
the data is already old when it arrives.

Also worth noting: a measurement taken against this PC's clock is only as good
as that clock, so it was checked against two external references before being
trusted — `pool.ntp.org` and `time.google.com` both agreed with the PC to
within 1 ms, confirming the ESP32 really is the one that is wrong.

## Attempted software fix that did not work

`configureGps()` sends, at every boot, volatile (RAM-only) commands to drop the
module to 1 Hz with only RMC and GGA enabled — in both u-blox UBX and MTK PMTK
dialects, so whichever chip it is should respond.

It had **no effect**: output stayed at 961 B/s with GSV, VTG and TXT still
present. The most likely explanation is that **ESP32 GPIO4 (TX) is not wired to
the GPS module's RX pin**, so the module cannot be configured from here at all.
The code is left in place because it will start working the moment that wire
exists.

## PPS appears not to be wired

A boot-time scan of 15 candidate GPIOs found pulses on GPIO14 only:

```
DIAG:   GPIO14 edges=28      (others all 0)
```

But that was with all 15 pins floating and interrupts attached. Once GPIO14 was
used on its own, it saw **fewer than 2 edges in 70 seconds**. That reads as
crosstalk from the adjacent, continuously busy RX line on GPIO15 rather than a
real signal. `ppsLive()` correctly reports no PPS.

Edges are now also qualified by interval (900–1100 ms) before being accepted as
a UTC second boundary, so neither a bouncing line nor a 5 Hz pulse can be
mistaken for one.

## What the server now claims about itself

Since it cannot currently do better than NMEA timing on a saturated link, it no
longer advertises itself as a primary reference:

```
LI=0 stratum=2 prec=-6 rootdisp=6.050s refid='GPS' offset=-5.289s
```

Stratum 2 instead of 1, and a root dispersion of ~6 s that genuinely brackets
the ~5 s error. A client weighing servers properly will now discount this one
rather than being told to trust it. Stratum 1 with microsecond precision is
claimed only on a qualified PPS lock.

## Open hardware items

1. **ESP32 GPIO4 → GPS module RX.** Enables `configureGps()`; should drop the
   link from 961 B/s to ~150 B/s and collapse the lag to tens of ms.
2. **GPS PPS pin → a free ESP32 GPIO** (GPIO14 is already in the board table).
   This is what buys microsecond accuracy and a legitimate stratum 1.
3. **Or** reconfigure the module once from a PC (u-center for u-blox) and save
   to its NVM: 1 Hz, RMC+GGA only, or 115200 baud. Then no RX wire is needed —
   set `GPSBaud` in the sketch to match if the rate changes.

---

# Resolution (2026-12-09)

The GPS is a **u-blox NEO-6M** on a round Pixhawk-style carrier, 6-pin JST-SH
1.0 mm: `GND, TX, RX, VCC, SDA, SCL`. The RX wire had come loose — which is
why the UBX configuration appeared to be ignored the day before. It was never
a protocol mismatch; the commands simply had nowhere to go.

With GPIO4 reconnected to the module's RX, everything downstream worked.

## Error, step by step

| state | offset | what changed |
|---|---|---|
| original sketch | −5.2 s, drifting | — |
| buffer + task fixes | −5.2 s, stable | stopped it getting worse |
| RX wire reconnected | **−0.395 s** | 1 Hz, RMC+GGA+GSV; link 961 → 230 B/s |
| GPS link at 115200 | **−0.101 s** | removed NMEA transmission time |

Verified throughout against `time.google.com` and `pool.ntp.org`, both of
which agreed with the measuring PC to ~1 ms.

## A bug of mine, found on the way

TinyGPSPlus's `isValid()` means "this field parsed with a good checksum", not
"the receiver has a fix". With no fix the NEO-6M still emits a default date,
and the code took it at face value:

```
ip=192.0.2.10 link=up pps=no sats=0 synced=yes epoch=943920001
```

943920001 is 29 November 1999, and it was being re-stamped there every second.
`gpsTimeTrustworthy()` now requires a real position fix, a current one, and a
year in 2025..2099. With no fix the server reports LI=3 / stratum 16 / `INIT`,
which tells every client to ignore it — the correct failure mode.

## Why 101 ms remains

Transmission time is gone at 115200. What is left is the module's own delay
between the navigation instant and emitting the sentence. It is remarkably
steady (±1 ms), and `NMEA_LATENCY_MS` exists to cancel it — the same idea as
ntpd's `fudge time2` for an NMEA refclock. It ships as 0 on purpose: a wrong
constant there is a silent error, and PPS removes the need for it.

## Remote diagnosis without a cable

The box is headless, so it answers a UDP packet on port 12345 with a status
dump:

```
ip=192.0.2.10 up=91s synced=yes pps=no sats=11 gps=545B/s baud=115200
fix_age=645ms loc_valid=yes year=2026
last=$GPGSV,4,4,13,24,69,280,35*4E
```

GSV is left enabled permanently (~250 B/s of the 11520 now available) so
satellite health is visible at any time.

## Still open

**PPS is not wired.** GPIO27 is configured and waiting. One wire from the
module's TIMEPULSE output — most easily tapped at LED2 — takes this from
~100 ms to microseconds and earns a legitimate stratum 1. Until then the
server honestly advertises stratum 2 with 50 ms root dispersion.

---

# Final: PPS wired, stratum 1 (2026-12-09)

PPS soldered from the NEO-6M's pin 3 (TIMEPULSE) to GPIO27.

```
ip=192.0.2.10 synced=yes pps=yes sats=8 gps=542B/s baud=115200
fix_age=171ms loc_valid=yes year=2026
gga =$GPGGA,110752.00,<lat>,N,<lon>,E,1,08,1.05,8.5,M,45.8,M,,*59
```

Measured against two external references at the same moment:

```
192.0.2.10     stratum=1 prec=-20 refid=GPS  offset=-0.001s
time.google.com  stratum=1 prec=-20 refid=GOOG offset=+0.000s
pool.ntp.org  stratum=1 prec=-25 refid=GPS  offset=+0.000s
```

## The whole arc

| state | offset |
|---|---|
| original sketch | −5.2 s, drifting, falsely stratum 1 |
| availability + honesty fixes | −5.2 s, stable, honestly stratum 2 |
| GPS RX wire reconnected | −0.395 s |
| GPS link moved to 115200 | −0.101 s |
| **PPS wired to GPIO27** | **≈ −0.001 s, genuine stratum 1** |

The residual is at the floor of the measurement method: WiFi round-trips of
11–24 ms make the midpoint estimate good to only a few ms. The real accuracy
is better than this can resolve.

`NMEA_LATENCY_MS` is now moot — the PPS path never uses it, and it stays 0.

## One more correction, made at the last step

`gpsTimeTrustworthy()` originally demanded a position fix. That was wrong for
a *time* server: a receiver holds good time on fewer satellites than it needs
to solve for position, and the box sat refusing to serve for nine minutes
while PPS ticked away beside it. It now accepts either evidence of satellite
lock — a current position fix, **or** a live qualified 1PPS — and adds 1 ms of
root dispersion when timing without a position fix, since the propagation
correction is then based on an estimated location.

## Operating notes

- The module's backup battery no longer holds state: `year=2000` at power-up
  means every power cut is a cold start. Allow ~10 minutes to reacquire, more
  indoors. Replacing the cell would make restarts much quicker.
- Config is RAM-only, re-sent at every boot: 1 Hz, GGA+RMC+GSV, 115200 baud.
  A power cycle returns the module to its factory 9600/5 Hz state and the
  firmware reconfigures it. Nothing was written to the module's EEPROM.
- Status over UDP port 12345. OTA as `ntp-gps-esp32` at 192.0.2.10.

---

# Status page (2026-12-09)

`http://192.0.2.10/` serves a live dashboard; `/api` returns the same data as
JSON. The page is in `webpage.h`, stored in flash and served from PROGMEM.
It is entirely self-contained — no CDN, no web fonts, no outbound requests —
because the box has to be able to explain itself on a network with no route to
the internet.

Shown: UTC clock ticking to milliseconds, local time in the viewer's own zone,
sync / stratum / 1PPS / fix indicators, satellites used and in view, HDOP, fix
age, GPS baud and throughput, stratum, root dispersion, NTP replies served,
position and uptime. When the board stops answering, the page dims itself and
says `unreachable` rather than showing stale numbers as if they were current.

## Keeping it clear of the clock

The web server is the lowest-priority task in the system, pinned to core 0:

| task | core | priority |
|---|---|---|
| NTP responder | 1 | 3 |
| GPS parser | 0 | 2 |
| Arduino loop (supervision, OTA) | 1 | 1 |
| Web UI | 0 | 1 |

Measured with three threads hammering both endpoints continuously:

```
idle          : n=10  mean=-0.0042s  spread=6.6ms
under web load: n=10  mean=-0.0038s  spread=4.8ms
134 web requests served during the test
```

No measurable effect on NTP timing. The spread in both cases is measurement
noise from WiFi round-trips, not clock error.

`currentStratum()` and `rootDispersion()` were factored out of the NTP path so
the page and the wire protocol cannot drift apart and report different
confidence in the same clock.

Flash after adding all of this: 80% of 1310720 bytes, so OTA still has room for
the second app partition.

---

# HTTPS (2026-12-12)

The web UI now runs on `esp_https_server` at port 443. Port 80 answers every
request with a 301 to the same path over TLS.

Before any of this was attempted the working firmware was archived and the
restore path was **tested**, not assumed — see `_backups/`. That turned out to
matter.

## The certificate, and a mistake worth recording

An EC P-256 key was chosen deliberately: an RSA-2048 private-key operation is
seconds of CPU on an ESP32, and this box's day job is keeping time.

The first EC certificate was rejected by the server, which looked exactly like
"mbedTLS here has no EC support". It was not. The certificate had been given:

```
keyUsage = digitalSignature, keyEncipherment, keyCertSign
```

`keyEncipherment` is meaningless for an EC key — ECDSA cannot do key
transport — and mbedTLS rejects such a certificate outright. The extension was
wrong, not the algorithm.

Falling back to RSA-2048 "worked", and the cost was measured:

| | handshake | NTP jitter idle | under 3 clients | device |
|---|---|---|---|---|
| RSA-2048 | **6.03 s** | 155 ms | 209 ms, packets lost | **rebooted** |
| EC P-256 | **1.05 s** | 5.5 ms | 7.0 ms, none lost | stable |

The RSA build was reverted within minutes of that measurement. The EC build,
with `keyUsage = digitalSignature, keyCertSign`, is what ships.

## Stability, measured rather than assumed

Four-minute soak with a browser session held open against the live server:

```
NTP samples      : 65, lost 0
offset mean      : -0.0025 s
offset p5..p95   : -0.0050 .. +0.0014 s
spread           : 8.2 ms
TLS polls served : 113  (session drops: 0)
lowest heap seen : 66956 bytes
reboots          : 0
VERDICT: STABLE
```

For comparison, the same measurement on the pre-HTTPS milestone gave an idle
spread of 5.5 ms. TLS costs roughly 2–3 ms of additional jitter and no lost
packets.

## Why port 80 is not a second httpd

Two `httpd` instances will not both start on this chip: whichever came up
second failed with `ESP_FAIL`, regardless of order. Port 80 therefore uses a
plain `WiFiServer` and a small task that reads the request line, reads the
`Host` header and writes a 301. It needs nothing else.

## Keeping it off the clock's back

- The TLS task is pinned to core 0 at the lowest priority. The NTP responder
  is on core 1 at a higher one and shares nothing with it but counters.
- `max_open_sockets = 1`. See "One TLS session is the ceiling" below: this is
  measured, not arbitrary.
- The status page polls every 2 s rather than every 1 s, and relies on
  keep-alive so an open page does not re-handshake continuously.
- During an OTA push the TLS server is *stopped*, not suspended: the update
  needs the heap more than a web page does.

## Certificates and addresses

The certificate names `ntp-gps-esp32`, `ntp-gps-esp32.local` and the device's
IP. mDNS is advertised, so `https://ntp-gps-esp32.local/` keeps a valid
certificate even if the address is later changed in the config portal. Change
the address and keep using the IP, and the name will no longer match — browse
by name, or regenerate with `python make_cert.py <new-ip>`.

`cert.h` holds the private key and is gitignored, as is the generated `.crt`.
Anyone cloning this repository generates their own.

## The captive portal, and the partition change it needed

The fallback AP used to come up as `ntp-rescue` with OTA live but nothing to
steer a browser at it: you had to know to type 192.168.4.1. It is now
`ntp-setup` and runs a wildcard DNS responder, so a phone or laptop that joins
it gets its own address back for every name it looks up. That is what makes the
"sign in to network" sheet open by itself.

In setup-AP mode the whole UI is served by one plain `httpd` on port 80, with
`/` mapped to the sign-in page and a `/*` wildcard that 302s anything else to
`http://192.168.4.1/`. TLS is deliberately not used there: the certificate
cannot name 192.168.4.1, so it would only produce a warning on a device that
has not been configured yet, and the AP is WPA2 so the link is encrypted
anyway. Only one `httpd` will start on this chip, so it is that one or the TLS
one, never both -- `maintainWebMode()` tears down and rebuilds on a mode
switch.

Adding it pushed the image past the 1.3 MB app partition of the `default`
scheme (it was already at 91%). The build now uses `min_spiffs`, which gives
1.9 MB per app slot and keeps two of them, so OTA still works:

    arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=min_spiffs

Flash usage went from 91% to 61%. Changing the partition table rewrites the
table itself, so this one update had to go over USB; everything after it is OTA
again. NVS lives at 0x9000 in both schemes, so the stored WiFi and admin
settings survived -- verified: the board came back on its static IP with the
same SSID, hostname and password after the repartition flash.

Testing the portal means reaching a code path that only runs when the board has
never joined a network. Rather than deliberately breaking the stored
credentials, there is a `FORCE_SETUP_AP` build flag; set it to 1 for a test
flash, confirm, and set it back. With it the boot log reads:

    Never joined the network -- starting setup AP 'ntp-setup'
    Setup AP at 192.168.4.1 with captive portal
    OTA ready as ntp-gps-esp32 on 192.168.4.1
    Captive portal serving on port 80

## One TLS session is the ceiling

Worth knowing, because it looks like a bug the first time you hit it. An
mbedTLS session costs about 44 KB here. Idle, the board has ~140 KB free but
its largest contiguous block is ~78 KB; after one session that block is ~35 KB,
which is less than the next session needs. So the limit is the largest free
block, not the total.

Measured with `tlsconc.py`, holding sessions open:

| sockets | 1st | 2nd | behaviour |
|---|---|---|---|
| 3 | ok | fails | `mbedtls_ssl_setup returned -0x008D`, browser sees a reset |
| 1 | ok | ok | oldest is purged first, new one completes |

`-0x008D` is `PSA_ERROR_INSUFFICIENT_MEMORY` (-141), which is worth writing
down because it reads like a TLS fault and is really just malloc failing.

With three sockets `httpd` accepts the second connection and only then does
`esp_tls` fail to allocate, so the connection is refused outright. With one
socket plus `lru_purge_enable`, `httpd` closes the idle connection before
accepting, and the new one succeeds. Same ceiling, but it serializes instead of
refusing -- and nothing the browser does produces an error. The heap floor
improved as a side effect: 114,676 bytes under soak against 66,956 bytes on the
three-socket build.

A single kept-alive session, which is what leaving the status page open
actually does, is stable: 28 polls and 1 drop over 60 s. Two clients hammering
in parallel will evict each other, by design; NTP does not care, measured
below.

Things that did *not* help, so as not to try them twice:

- `esp_bt_controller_mem_release(ESP_BT_MODE_BTDM)` -- the core has already
  released it. Free heap and largest free block were byte-for-byte unchanged.
- Raising `max_open_sockets`. The number never was the constraint.

Lowering the mbedTLS content-length would be the real fix, but it is baked into
the precompiled Arduino libraries and cannot be set from a sketch.

## Soak after the portal and repartition

Four minutes with a browser session held open, `min_spiffs`, one socket:

    NTP samples      : 65, lost 0
    offset mean      : -0.0032 s
    offset p5..p95   : -0.0062 .. -0.0001 s
    spread           : 10.1 ms
    lowest heap seen : 114676 bytes
    reboots          : 0
    VERDICT: STABLE

Then, in order: HTTPS suite all pass, auth suite all nine pass, OTA push over
the new partition table succeeded, and the board came back stratum 1 with
`refid=GPS`, root dispersion 1 ms and offsets of a few ms.

Note on `authtest.py`: it used to point at `http://`, and every POST was 301d
to HTTPS and replayed as a GET, which the API endpoints correctly answered with
405. The tests were wrong, not the firmware. It now uses `https://` with the
device certificate as its trust anchor.

`/api/scan` was checked directly while unauthenticated: it returns the sign-in
page, not JSON, so the list of nearby SSIDs is not readable without logging in.

## mDNS: the device is fine, this PC is not

`https://ntp-gps-esp32.local/` stopped resolving from the workstation. The
board is answering correctly -- a unicast mDNS A query to it returns
the board's own address -- but the multicast path on this PC does not work,
and it has
a Hyper-V virtual switch (`vEthernet (VMs External)`) alongside the Ethernet
adapter, which is the usual reason. Nothing to fix in the firmware.
`ntp.joon.local` goes through real DNS and is the name on the certificate's CN,
so it is unaffected.

## The accept-fail loop: why max_open_sockets MUST be 1

This one took the whole box off the network, so it is worth the detail.

A single mbedTLS session costs about 44 KB. Idle, the largest contiguous free
block is ~78 KB; once one session exists it is ~35 KB, which is less than a
second session needs. That part was already known. What was not known is what
happens when a *browser* meets that limit.

With `max_open_sockets` greater than 1, `httpd` accepts the second TCP
connection and only then asks esp_tls to create the session, which fails:

    E esp-tls-mbedtls: mbedtls_ssl_setup returned -0x008D
    E esp_https_server: esp_tls_create_server_session failed, 0x0001
    E httpd: httpd_accept_conn: session creation failed

A browser retries immediately, so this repeats about **25 times a second**,
indefinitely. Core 0 is pinned servicing failed accepts and the device
disappears entirely: no web, no NTP, no ICMP. Captured from the serial console
with timestamps 40 ms apart. The board came back the moment the browser tab
was closed, which is what identified the cause.

A second browser is not needed to trigger it -- one tab left open on the
status page is enough, because the page reconnects on every failed poll. That
is almost certainly what took the server off the network overnight.

With one socket, `httpd` never attempts a second session, so the loop cannot
begin. Two clients then simply take turns: each new connection purges the
previous one, each client gets roughly every other poll, and the device is
untroubled. Measured over 150 s with two simulated tabs polling every 2 s:

    tab 1 polls : 31 ok, 33 failed
    tab 2 polls : 33 ok, 30 failed
    NTP samples : 149, lost 0
    offset mean : -0.0035 s
    spread      : 19.9 ms
    after       : up 212 s (no reboot), heap 180580, maxblk 110580
    VERDICT: NTP UNAFFECTED

Half the web polls fail by design; not one NTP sample did. A single client --
the normal case -- sees none of this: all HTTPS and auth checks pass and a
real Chrome tab polls indefinitely without a miss.

Because a blocked second client is left waiting rather than refused, the page
now puts a 4 s `AbortController` deadline on each poll and, if it has never
once succeeded, shows a plain message saying the board serves one browser at
a time. Without the deadline the second tab sat on dashes forever with no
explanation, which is how this was first noticed.

### Do not "fix" this by raising the socket count

It looks like the obvious lever and it is the opposite of one. The sequence
tried here, in order:

1. `max_open_sockets = 3` (original). One tab fine; a second tab triggers the
   accept-fail loop and the device drops off the network.
2. `= 1`. Stable, but a blocked tab hangs with no explanation.
3. Back to `= 3` on the strength of the hang. Wrong: that reintroduced the
   outage, which is far worse than a hang.
4. `= 1` plus the poll deadline and the on-page message. This is the shipped
   configuration.

Lowering the mbedTLS content length would raise the real ceiling, but it is
compiled into the precompiled Arduino libraries and cannot be set from a
sketch.

## OTA is password-protected, and a refusal is harmless

`ArduinoOTA.setPassword()` is set from `credentials.h`. Verified by pushing
with a deliberately wrong password:

    espota: exit 1 | [ERROR]: Please check your password and try again

The board refused it and was probed every 6 s for a minute afterwards: uptime
climbed continuously, still synced and PPS-locked. A failed OTA attempt is not
a way to disturb the time service.

Worth being clear about the limits: ArduinoOTA uses an MD5 challenge-response,
so the password is not sent in clear but is not strong against someone who can
capture the exchange; the image is not signed; and secure boot and flash
encryption are not enabled, so physical access means full read of the flash.
Appropriate for a home LAN, not for exposure to the internet.

## Powering it from a PC's USB port

The board was moved to the workstation's USB port for the partition flash, and
that turned out to be its own source of outages. While the PC sleeps the board
has no reliable power, and opening or closing the COM port drives the USB
control lines that are wired to EN, which can park the chip in reset: silent,
not running, nothing on the network. Twice during this session the device was
found in exactly that state, with zero bytes on the serial console, and a
reset with the port held open brought it back.

For service, power it from a plain USB wall adapter rather than a computer.

## The certificate was a CA, and that was a mistake

The original `make_cert.py` produced a single self-signed certificate with
`basicConstraints CA:true` and `keyUsage keyCertSign`, and the instructions
said to install it in the Windows **Trusted Root** store. That works, and the
padlock is clean, but the consequence is out of all proportion to the job:

- A trusted root may vouch for *any* name, not merely the ones in its SAN
  list. The installed certificate had no name constraints and ran to 2036.
- Its private key sat in the ESP32's flash, which is not encrypted.
- So anyone who took the board over -- through the OTA port, or a flaw in the
  TLS stack -- could mint a certificate for any website and the workstation
  would accept it without a warning.

Physical access is explicitly out of scope for this build: USB recovery is
meant to stay easy, and secure boot and flash encryption are deliberately off.
That decision does not rescue the CA certificate, because the key was also
reachable over the network, which is the surface that does have to hold.

### What replaced it

Two tiers. A small CA is generated once and kept in `_ntp-ca/`, one level
above the sketch folder so it is nowhere near the repository. Only its
certificate is installed as trusted; its key never leaves the PC. The device
gets a leaf signed by it:

    CA   : CA=True, pathlen:0, keyCertSign + cRLSign
           nameConstraints: .joon.local, .local, ntp-gps-esp32, <ip>/32
           excluded: email, URI
    LEAF : CA=False, digitalSignature, extKeyUsage serverAuth
           SAN: ntp-gps-esp32, ntp-gps-esp32.local, ntp.joon.local, <ip>

The leaf can sign nothing. Stealing it buys the ability to impersonate this
board and nothing else. The CA is name-constrained as well, so even that key
cannot vouch for anything outside the device's own names -- Windows and Chrome
both enforce name constraints.

Verified against the running device using the CA as the only trust anchor,
with the Windows store out of the picture entirely:

    PASS ntp.joon.local   verified against the CA | leaf CN=ntp.joon.local | 200 OK
    PASS <device-ip>      verified against the CA | leaf CN=ntp.joon.local | 200 OK

### The part that is also just easier

The trust anchor is now independent of the device's names. Changing the
hostname or the IP means reissuing the leaf and pushing it over OTA; nothing
has to be re-trusted in Windows. With the old arrangement every address change
meant a new root certificate and another trip through `certutil` on every
machine that browses to it.

`openssl req` in the Git-for-Windows build does not accept `-extfile`, hence
the `-addext` arguments for the CA; `openssl x509 -req` does accept it, so the
leaf uses an extension file.

## What a LAN attacker can and cannot do

Physical access is out of scope by choice. Over the network, as it stands:

- The configuration pages, the Wi-Fi scan and every API need a session.
  `/api/scan` was checked unauthenticated and returns the sign-in page, not
  the list of nearby networks.
- Admin passwords are PBKDF2-HMAC-SHA256, 20000 iterations, 16-byte salt, and
  a wrong guess costs a deliberate 600 ms. There is no lockout; the delay plus
  the KDF is what makes online guessing impractical.
- The password reset needs the BOOT button held for 5 s. There is no network
  path to it.
- OTA is password-protected and a wrong password is refused without
  disturbing the time service (measured: uptime climbed straight through a
  refused push). The authentication is an MD5 challenge-response and the image
  is not signed, so the OTA password is the whole gate -- it is a LAN-grade
  lock, and the board should never be port-forwarded.
- The UDP status port on 12345 answers anyone on the LAN with the device's
  position, address, uptime and heap. No credentials in it, but it is the
  station's coordinates, and it is unauthenticated by design so a headless box
  can be diagnosed without a console.
