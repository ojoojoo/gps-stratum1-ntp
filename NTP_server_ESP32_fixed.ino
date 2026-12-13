// GPS/PPS-backed stratum-1 NTP server for ESP32, with OTA.
//
// Rewritten to fix the intermittent "disappears from the network" behaviour.
// See NOTES.md in this folder for what changed and why.

#include <ETH.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <DNSServer.h>
#include <TinyGPSPlus.h>
#include <esp_http_server.h>
#include <esp_https_server.h>
#include <sys/time.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "credentials.h"   // first-boot defaults only; runtime config is in NVS
#include "config.h"        // Settings, NVS load/save, password hashing, sessions
#include "webpage.h"       // WEB_PAGE, LOGIN_PAGE, CONFIG_PAGE, served from flash
#include "cert.h"          // SERVER_CERT_PEM / SERVER_KEY_PEM; see make_cert.py

// Hold this for 5 s while running to clear the admin password. It is the BOOT
// button present on most ESP32 dev boards, read after startup, so it does not
// interfere with the strapping behaviour at reset.
#define RECOVERY_PIN 0
#define RECOVERY_HOLD_MS 5000

// ---------------------------------------------------------------------------
// BOARD SELECTION  --  set this ONCE to match your actual hardware.
// The old sketch cycled through all three on every boot via EEPROM, which is
// why it came up on the wrong pins / wrong PHY two boots out of three.
//   0 = LilyGo PoE        (Ethernet)
//   1 = WT32-ETH01        (Ethernet)
//   2 = WiFi only         (no Ethernet hardware)
// ---------------------------------------------------------------------------
#define BOARD_INDEX 2

// ---------------------------------------------------------------------------
// Network settings live in credentials.h, which is NOT in version control:
//   local_IP, gateway, subnet, primaryDNS, secondaryDNS, OTA_HOSTNAME
// Copy credentials.h.example to credentials.h and fill in your own.
// ---------------------------------------------------------------------------

#define GPSBaud 9600
// The module powers up at 9600, where a second's worth of NMEA takes most of a
// second to transmit -- that transmission time is the residual ~395 ms error.
// At 115200 the same block takes ~45 ms. Set to 9600 to disable the switch.
#define GPS_TARGET_BAUD 115200
#define NTP_PORT 123
// Send any UDP packet here and the board replies with a plain-text status
// dump. This is how a headless box gets diagnosed without a serial cable.
#define STATUS_PORT 12345

// Fixed latency between the UTC instant an NMEA sentence describes and the
// moment we finish parsing it -- the module's own processing delay, once
// transmission time has been removed by running the link at 115200.
// Measured on this unit against time.google.com as a steady 101 ms (+-1 ms).
// This is the same idea as ntpd's "fudge time2" for an NMEA refclock.
// It is deliberately 0 by default: a wrong constant here is a silent error,
// and wiring PPS removes the need for it entirely. Applies to the NMEA path
// only; a PPS lock never uses it.
#define NMEA_LATENCY_MS 0

// Treat the clock as unsynchronised if GPS/PPS has been quiet this long (ms).
#define SYNC_TIMEOUT_MS 60000UL
// Only step the system clock when it is off by more than this (microseconds).
#define STEP_THRESHOLD_US 2000L
// Same, for the NMEA path. The ESP32 crystal is good for tens of ppm, so a
// coarse dead band here lets the clock sawtooth by that much between
// corrections; keep it tight enough that drift never becomes visible.
#define NMEA_STEP_THRESHOLD_US 5000L
// Restart if the network cannot be restored within this long (ms).
#define NET_DEAD_RESTART_MS 300000UL
// Restart if a worker task stops making progress for this long (ms).
#define TASK_STALL_RESTART_MS 30000UL

// Diagnostic build: dump GPS link rate, sentence types and PPS intervals to
// serial, and scan candidate pins for a 1 Hz pulse at boot (costs 6 s of
// startup). Set to 1 when investigating the GPS wiring; 0 for normal running.
// The link-saturation measurement that feeds root dispersion runs either way.
#define GPS_DIAG 0

#define DEBUG_STANDARD 1
#if DEBUG_STANDARD
#define DEBUG_PRINT(x) Serial.print(x)
#define DEBUG_PRINTLN(x) Serial.println(x)
#else
#define DEBUG_PRINT(x)
#define DEBUG_PRINTLN(x)
#endif

// ---------------------------------------------------------------------------
// Board table
// ---------------------------------------------------------------------------
struct BoardConfig {
  const char *boardName;
  bool hasEthernet;
  eth_phy_type_t phyType;
  int ethAddr;
  int powerPin;
  int mdcPin;
  int mdioPin;
  eth_clock_mode_t clkMode;
  int rxPin;   // GPS RX (into ESP32)
  int txPin;   // GPS TX
  int ppsPin;  // 1PPS input
};

static const BoardConfig boardConfigs[] = {
  {"LilyGo PoE", true, ETH_PHY_LAN8720, 0, 5, 23, 18, ETH_CLOCK_GPIO17_OUT, 15, 4, 14},
  {"WT32-ETH01", true, ETH_PHY_LAN8720, 1, 16, 23, 18, ETH_CLOCK_GPIO0_IN, 15, 4, 2},
  // PPS expected on GPIO27: a plain GPIO with no strapping function and no
  // boot-time output, unlike GPIO14 (JTAG/HSPI) which can drive briefly at
  // reset and fight the GPS module's push-pull PPS output.
  {"WiFi Only", false, ETH_PHY_LAN8720, 0, -1, -1, -1, ETH_CLOCK_GPIO17_OUT, 15, 4, 27},
};

static const BoardConfig &cfg = boardConfigs[BOARD_INDEX];

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static TinyGPSPlus gps;
static HardwareSerial gpsSerial(1);
static WiFiUDP udp;
static WiFiUDP statusUdp;
static httpd_handle_t httpsSrv = NULL;   // 443, the UI in station mode
static httpd_handle_t httpSrv = NULL;    // 80, the whole UI in setup-AP mode
// Port 80 only ever answers with a redirect, so it uses a plain listener
// rather than a second httpd instance: two of those will not both start on
// this chip -- whichever came up second failed with ESP_FAIL.
static WiFiServer redirectSrv(80);
static bool redirectUp = false;
// Captive portal: in setup-AP mode every DNS query is answered with our own
// address, so whatever the phone or laptop probes for lands here and the
// "sign in to network" sheet opens by itself.
static DNSServer dnsServer;
static bool dnsUp = false;
#define SETUP_AP_SSID "ntp-setup"

// Set to 1 to boot straight into setup-AP mode. This is how the captive portal
// gets tested without deliberately breaking the stored WiFi credentials, which
// would otherwise be the only way to reach that code path. Keep it 0 in any
// build flashed for service.
#define FORCE_SETUP_AP 0
static char webErr[80] = "";             // why a listener failed, if it did
static volatile uint32_t ntpServed = 0;

static volatile uint32_t ppsMicros = 0;      // micros() at last PPS edge
static volatile uint32_t ppsCount = 0;       // edges seen
static uint32_t ppsCountSeen = 0;            // edges consumed by gpsTask
static volatile uint32_t lastPpsMillis = 0;  // millis() when an edge was last seen

static volatile uint32_t lastSyncMillis = 0; // millis() of last good clock set
static volatile bool everSynced = false;

static volatile uint32_t gpsHeartbeat = 0;
static volatile uint32_t ntpHeartbeat = 0;

// Bytes/s arriving from the GPS. 9600 8N1 carries 960 B/s, so a figure at that
// ceiling means the module's own output queue is saturated and its sentences
// are arriving seconds late. We cannot fix that from here, but we can stop
// pretending the resulting time is good -- see handleNTPRequest().
static volatile uint32_t gpsBytes = 0;
static uint32_t gpsRate = 0;

// Most recent sentences, kept for the UDP status endpoint so the box can be
// diagnosed over the network with no serial console attached.
static char lastSentence[100] = {0};
static char lastGsv[100] = {0};
static char lastGga[100] = {0};
static char diagTalkers[160] = {0};
static volatile uint32_t lastSentenceMillis = 0;
static uint32_t gpsBaud = GPSBaud;

static bool usingWiFi = false;
static IPAddress boundIP(0, 0, 0, 0);
static bool udpStarted = false;
static bool otaStarted = false;
static volatile bool otaInProgress = false;
static uint32_t netDownSince = 0;
static bool everConnected = false;
static bool rescueActive = false;

static TaskHandle_t gpsTaskHandle = NULL;
static TaskHandle_t ntpTaskHandle = NULL;


// ---------------------------------------------------------------------------
// UTC conversion without mktime()/TZ. The old sketch used mktime(), whose
// result depends on the TZ environment variable -- a silent source of whole-
// hour errors. This is unambiguous.
// ---------------------------------------------------------------------------
static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}

static time_t utcToEpoch(int year, int month, int day, int hour, int min, int sec) {
  return (time_t)(daysFromCivil(year, month, day) * 86400LL + hour * 3600 + min * 60 + sec);
}

// ---------------------------------------------------------------------------
// PPS: the ISR only latches a timestamp. The old sketch spun in
// `while (!PPSsignal) {}` inside the GPS task with no timeout and no yield,
// which starved core 0 (where the NTP task also ran) and hung forever if the
// GPS lost its fix.
// ---------------------------------------------------------------------------
void IRAM_ATTR PPS_ISR() {
  ppsMicros = micros();
  ppsCount++;
}

static bool isSynced() {
  if (!everSynced) return false;
  return (millis() - lastSyncMillis) < SYNC_TIMEOUT_MS;
}

// PPS presence is evaluated continuously, not probed once at boot. Most GPS
// modules only start emitting 1PPS after their first fix, which can be minutes
// after power-up, so a one-shot check at startup decides "no PPS" forever and
// silently leaves the server on NMEA-only timing.
static bool ppsLive() {
  return lastPpsMillis != 0 && (millis() - lastPpsMillis) < 3000;
}

// ---------------------------------------------------------------------------
// Network
// ---------------------------------------------------------------------------
static IPAddress currentIP() {
  if (rescueActive) return WiFi.softAPIP();
  return usingWiFi ? WiFi.localIP() : ETH.localIP();
}

static bool netUp() {
  if (rescueActive) return true;
  IPAddress ip = currentIP();
  if (ip == IPAddress(0, 0, 0, 0)) return false;
  return usingWiFi ? (WiFi.status() == WL_CONNECTED) : ETH.linkUp();
}

// Last-resort reachability. If the board has NEVER managed to join the network
// since boot, rebooting will not fix it (wrong SSID, wrong password, AP gone),
// and with no Ethernet and no USB there would be no way back in. So bring up
// our own access point with OTA running on it: join "ntp-rescue" from a laptop
// and push a corrected build to 192.168.4.1 instead of fetching the board.
static void startRescueAP() {
  if (rescueActive) return;
  DEBUG_PRINTLN("Never joined the network -- starting setup AP '" SETUP_AP_SSID "'");
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(SETUP_AP_SSID, OTA_PASSWORD);
  rescueActive = true;
  otaStarted = false;   // re-announce OTA on the AP address
  udpStarted = false;
  boundIP = IPAddress(0, 0, 0, 0);

  // Answer every name with our own address. Phones and laptops probe a known
  // URL after joining a network; pointing those at us is what makes the
  // configuration page open on its own instead of having to be found.
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsUp = dnsServer.start(53, "*", WiFi.softAPIP());

  DEBUG_PRINT("Setup AP at ");
  DEBUG_PRINT(WiFi.softAPIP());
  DEBUG_PRINTLN(dnsUp ? " with captive portal" : " (DNS failed)");
}

static void startWiFi() {
  usingWiFi = true;
  rescueActive = false;
  if (dnsUp) {
    dnsServer.stop();
    dnsUp = false;
  }
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  // Modem sleep is why LAN pings to this board were 65-210 ms instead of <5 ms,
  // and why UDP requests were being missed outright.
  WiFi.setSleep(false);

  if (settings.dhcp) {
    // Passing zeroes clears a previous static configuration and re-enables the
    // DHCP client; without this, switching back to DHCP silently does nothing.
    WiFi.config((uint32_t)0, (uint32_t)0, (uint32_t)0);
  } else if (!WiFi.config(IPAddress(settings.ip), IPAddress(settings.gw),
                          IPAddress(settings.mask), IPAddress(settings.dns1),
                          IPAddress(settings.dns2))) {
    DEBUG_PRINTLN("WiFi static IP config failed");
  }
  WiFi.setHostname(settings.host);
  WiFi.begin(settings.ssid, settings.pass);
}

static bool startEthernet() {
  if (cfg.powerPin >= 0) {
    pinMode(cfg.powerPin, OUTPUT);
    digitalWrite(cfg.powerPin, LOW);
    delay(100);
    digitalWrite(cfg.powerPin, HIGH);
    delay(100);
  }
  if (!ETH.begin(cfg.phyType, cfg.ethAddr, cfg.mdcPin, cfg.mdioPin, cfg.powerPin, cfg.clkMode)) {
    DEBUG_PRINTLN("ETH.begin() failed");
    return false;
  }
  ETH.setHostname(settings.host);
  // The old sketch only applied the static IP on the WiFi path, so on Ethernet
  // the server's address was whatever DHCP handed out -- or nothing at all.
  if (!settings.dhcp &&
      !ETH.config(IPAddress(settings.ip), IPAddress(settings.gw),
                  IPAddress(settings.mask), IPAddress(settings.dns1),
                  IPAddress(settings.dns2))) {
    DEBUG_PRINTLN("ETH static IP config failed");
  }
  uint32_t t0 = millis();
  while (ETH.localIP() == IPAddress(0, 0, 0, 0) && millis() - t0 < 8000) delay(100);
  return ETH.localIP() != IPAddress(0, 0, 0, 0);
}

static void initNetwork() {
  DEBUG_PRINT("Board: ");
  DEBUG_PRINTLN(cfg.boardName);

  bool ok = false;
  if (cfg.hasEthernet) {
    ok = startEthernet();
    if (ok) {
      usingWiFi = false;
      WiFi.mode(WIFI_OFF);
      DEBUG_PRINT("Ethernet up, IP ");
      DEBUG_PRINTLN(ETH.localIP());
    } else {
      DEBUG_PRINTLN("Ethernet failed, falling back to WiFi");
    }
  }
  if (!ok) {
    startWiFi();
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) delay(250);
    if (WiFi.status() == WL_CONNECTED) {
      DEBUG_PRINT("WiFi up, IP ");
      DEBUG_PRINTLN(WiFi.localIP());
    } else {
      DEBUG_PRINTLN("WiFi failed; will keep retrying in loop()");
    }
  }
}

// Rebind the UDP socket whenever the interface address changes. An ESP32 UDP
// socket bound to an old address silently stops receiving after a reconnect --
// the board stays pingable but answers no NTP. The old sketch called
// udp.begin(123) exactly once, at boot.
static void maintainUdp() {
  IPAddress ip = currentIP();
  if (!netUp()) return;
  if (!udpStarted || ip != boundIP) {
    if (udpStarted) {
      udp.stop();
      statusUdp.stop();
    }
    udpStarted = udp.begin(NTP_PORT) == 1;
    statusUdp.begin(STATUS_PORT);
    boundIP = ip;
    DEBUG_PRINT("UDP bound on ");
    DEBUG_PRINT(ip);
    DEBUG_PRINTLN(udpStarted ? " ok" : " FAILED");
    // Advertise the name so https://<host>.local keeps a valid certificate
    // even if the address later changes.
    MDNS.end();
    if (MDNS.begin(settings.host)) {
      MDNS.addService("https", "tcp", 443);
      MDNS.addService("ntp", "udp", 123);
    }
  }
}

// ---------------------------------------------------------------------------
// OTA -- the whole point of this rebuild. Flash this once over USB and every
// later update can go over the network.
// ---------------------------------------------------------------------------
static void initOTA() {
  if (otaStarted || !netUp()) return;

  ArduinoOTA.setHostname(settings.host);
  ArduinoOTA.setPassword(OTA_PASSWORD);

  ArduinoOTA.onStart([]() {
    otaInProgress = true;
    DEBUG_PRINTLN("OTA start -- quiescing tasks");
    detachInterrupt(digitalPinToInterrupt(cfg.ppsPin));
    if (gpsTaskHandle) vTaskSuspend(gpsTaskHandle);
    if (ntpTaskHandle) vTaskSuspend(ntpTaskHandle);
    // Shut the TLS server down rather than suspending it: an OTA image needs
    // the heap far more than a web page does mid-update.
    stopWebServers();
    if (udpStarted) {
      udp.stop();
      udpStarted = false;
    }
  });
  ArduinoOTA.onEnd([]() { DEBUG_PRINTLN("OTA done, rebooting"); });
  ArduinoOTA.onError([](ota_error_t e) {
    DEBUG_PRINT("OTA error ");
    DEBUG_PRINTLN((int)e);
    otaInProgress = false;
    if (gpsTaskHandle) vTaskResume(gpsTaskHandle);
    if (ntpTaskHandle) vTaskResume(ntpTaskHandle);
    startWebServers();
  });
  ArduinoOTA.onProgress([](unsigned int p, unsigned int t) {
    if (t && (p % (t / 10 ? t / 10 : 1)) < 1024) {
      DEBUG_PRINT("OTA ");
      DEBUG_PRINT((p * 100) / t);
      DEBUG_PRINTLN("%");
    }
  });

  ArduinoOTA.begin();
  otaStarted = true;
  DEBUG_PRINT("OTA ready as ");
  DEBUG_PRINT(OTA_HOSTNAME);
  DEBUG_PRINT(" on ");
  DEBUG_PRINTLN(currentIP());
}

// ---------------------------------------------------------------------------
// GPS
// ---------------------------------------------------------------------------
static void initGPS() {
  // 9600 baud NMEA is ~960 bytes/s. The default 256-byte UART buffer overflows
  // in well under a second, which is how the old sketch ended up parsing
  // seconds-old sentences and setting the clock backwards.
  gpsSerial.setRxBufferSize(2048);
  gpsSerial.begin(GPSBaud, SERIAL_8N1, cfg.rxPin, cfg.txPin);
  DEBUG_PRINT("GPS on RX=");
  DEBUG_PRINT(cfg.rxPin);
  DEBUG_PRINT(" TX=");
  DEBUG_PRINTLN(cfg.txPin);
}

// ---------------------------------------------------------------------------
// Trim the GPS module's output to fit the link.
//
// The module ships configured for ~5 Hz with GGA+GSV+GLL+RMC+VTG+TXT enabled,
// which is ~1100 bytes/s. A 9600 8N1 line carries 960 bytes/s, so the module's
// own output queue runs permanently full: sentences arrive several seconds
// late and bytes get dropped mid-sentence. That is the real cause of the
// ~5 s error -- no amount of buffering on the ESP32 side can fix it.
//
// Everything below is volatile (RAM-only) configuration: a power cycle puts
// the module back exactly as it was. Nothing is written to its NVM.
// ---------------------------------------------------------------------------
static void sendNmeaCmd(const char *body) {
  uint8_t ck = 0;
  for (const char *p = body; *p; p++) ck ^= (uint8_t)*p;
  gpsSerial.printf("$%s*%02X\r\n", body, ck);
  gpsSerial.flush();
  delay(120);
}

static void sendUbx(uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t len) {
  uint8_t hdr[6] = {0xB5, 0x62, cls, id, (uint8_t)(len & 0xFF), (uint8_t)(len >> 8)};
  uint8_t a = 0, b = 0;
  for (int i = 2; i < 6; i++) { a += hdr[i]; b += a; }
  for (uint16_t i = 0; i < len; i++) { a += payload[i]; b += a; }
  gpsSerial.write(hdr, 6);
  if (len) gpsSerial.write(payload, len);
  gpsSerial.write(a);
  gpsSerial.write(b);
  gpsSerial.flush();
  delay(120);
}

static void configureGps() {
  DEBUG_PRINTLN("Configuring GPS: 1 Hz, RMC+GGA only (RAM only, reverts on power cycle)");

  // u-blox CFG-RATE: 1000 ms between measurements, one solution each.
  const uint8_t rate[6] = {0xE8, 0x03, 0x01, 0x00, 0x01, 0x00};
  sendUbx(0x06, 0x08, rate, 6);

  // u-blox CFG-MSG: per-message output rate on every port.
  const uint8_t keep = 1, off = 0;
  // GSV carries satellites-in-view and their signal strengths -- useless for
  // timekeeping, essential for diagnosing why there is no fix. At 1 Hz it
  // costs ~250 B/s, which the link can now afford.
  // Kept on permanently: ~250 B/s of the 960 available, in exchange for being
  // able to see satellite health on a headless box that has no serial console.
  const uint8_t gsv = 1;
  const uint8_t ids[7]  = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x41};
  const uint8_t want[7] = {keep, off,  off,  gsv,  keep, off,  off};
  //                       GGA   GLL   GSA   GSV   RMC   VTG   TXT
  for (int i = 0; i < 7; i++) {
    const uint8_t p[8] = {0xF0, ids[i], want[i], want[i], want[i], want[i], want[i], want[i]};
    sendUbx(0x06, 0x01, p, 8);
  }

  // MTK equivalents, harmlessly ignored by u-blox parts and vice versa.
  sendNmeaCmd("PMTK220,1000");
  sendNmeaCmd("PMTK314,0,1,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0");

#if GPS_TARGET_BAUD != GPSBaud
  // CFG-PRT: move UART1 to the faster rate, then follow it. RAM-only, so a
  // power cycle puts the module back to 9600 and this sequence runs again.
  const uint32_t b = GPS_TARGET_BAUD;
  const uint8_t prt[20] = {
      0x01, 0x00,                                      // portID 1, reserved
      0x00, 0x00,                                      // txReady
      0xD0, 0x08, 0x00, 0x00,                          // mode: 8N1
      (uint8_t)(b), (uint8_t)(b >> 8),                 // baudRate
      (uint8_t)(b >> 16), (uint8_t)(b >> 24),
      0x07, 0x00,                                      // inProtoMask
      0x03, 0x00,                                      // outProtoMask
      0x00, 0x00, 0x00, 0x00};
  sendUbx(0x06, 0x00, prt, 20);
  delay(150);
  gpsSerial.updateBaudRate(GPS_TARGET_BAUD);
  gpsBaud = GPS_TARGET_BAUD;
  delay(150);
  DEBUG_PRINT("GPS link moved to ");
  DEBUG_PRINTLN(GPS_TARGET_BAUD);
#endif
}

static void initPPS() {
  pinMode(cfg.ppsPin, INPUT);
  DEBUG_PRINT("Watching PPS on GPIO");
  DEBUG_PRINTLN(cfg.ppsPin);
  // Stay attached for the life of the program. ppsLive() decides from recent
  // edges, so PPS is picked up whenever the fix arrives and dropped again if
  // the signal stops -- no boot-time probe to get wrong either way.
  attachInterrupt(digitalPinToInterrupt(cfg.ppsPin), PPS_ISR, RISING);
}

#if GPS_DIAG
// Candidate pins for a stray 1PPS line. Deliberately excludes the GPS UART
// pins, the USB serial pins and the flash pins.
static const int diagPins[] = {2, 12, 13, 14, 16, 17, 25, 26, 27, 32, 33, 34, 35, 36, 39};
static const int nDiagPins = sizeof(diagPins) / sizeof(diagPins[0]);
static volatile uint32_t diagCounts[nDiagPins] = {0};

static void IRAM_ATTR diagISR(void *arg) {
  (*(volatile uint32_t *)arg)++;
}

static void scanPpsPins() {
  Serial.println("DIAG: scanning candidate pins for a 1 Hz pulse (6 s)...");
  for (int i = 0; i < nDiagPins; i++) {
    pinMode(diagPins[i], INPUT);
    attachInterruptArg(digitalPinToInterrupt(diagPins[i]), diagISR,
                       (void *)&diagCounts[i], RISING);
  }
  delay(6000);
  for (int i = 0; i < nDiagPins; i++) {
    detachInterrupt(digitalPinToInterrupt(diagPins[i]));
    Serial.printf("DIAG:   GPIO%-2d edges=%lu%s\n", diagPins[i],
                  (unsigned long)diagCounts[i],
                  (diagCounts[i] >= 4 && diagCounts[i] <= 8) ? "   <== looks like 1PPS" : "");
  }
}

static uint32_t ppsIntervals[8] = {0};
static uint8_t ppsIntIdx = 0;
#endif

// TinyGPSPlus's isValid() only means "this field parsed with a good checksum",
// NOT "the receiver has a fix". With no fix the NEO-6M still emits a default
// date -- observed as 1999-11-29 -- and taking that at face value sets the
// clock 27 years into the past and then re-stamps it there every second.
// Require an actual position fix, a recent one, and a sane year.
static bool gpsTimeTrustworthy() {
  if (!gps.date.isValid() || !gps.time.isValid()) return false;
  int y = gps.date.year();
  if (y < 2025 || y > 2099) return false;         // catches the default date

  // Two independent ways to know the receiver really is locked to satellites:
  //
  //  - a current position fix, or
  //  - a live 1PPS, which the module only emits once it has satellite time.
  //
  // Requiring the position fix alone was too strict for a *time* server: a
  // receiver can hold good time on fewer satellites than it needs to solve
  // for position, and would sit there refusing to serve while PPS ticked away.
  if (ppsLive()) return true;
  return gps.location.isValid() && gps.location.age() <= 2500;
}

static void setClock(time_t sec, int32_t usec) {
  struct timeval tv;
  tv.tv_sec = sec;
  tv.tv_usec = usec;
  settimeofday(&tv, NULL);
  lastSyncMillis = millis();
  everSynced = true;
}

static void gpsTask(void *) {
  uint32_t lastNoPpsSet = 0;
  for (;;) {
    gpsHeartbeat++;

    // Always drain the UART first so sentences never go stale.
    static char lineBuf[100];
    static int lineLen = 0;
    while (gpsSerial.available()) {
      char c = gpsSerial.read();
      gps.encode(c);
      gpsBytes++;
      if (c == '$') {
        lineLen = 0;
        lineBuf[lineLen++] = c;
      } else if (lineLen > 0) {
        if (c == '\r' || c == '\n') {
          lineBuf[lineLen] = 0;
          // Record the sentence, and the set of distinct sentence types seen.
          strncpy(lastSentence, lineBuf, sizeof(lastSentence) - 1);
          if (strstr(lineBuf, "GSV")) strncpy(lastGsv, lineBuf, sizeof(lastGsv) - 1);
          if (strstr(lineBuf, "GGA")) strncpy(lastGga, lineBuf, sizeof(lastGga) - 1);
          lastSentenceMillis = millis();
          if (lineLen >= 6) {
            char tag[8] = {0};
            strncpy(tag, lineBuf + 1, 5);
            if (!strstr(diagTalkers, tag) &&
                strlen(diagTalkers) + 7 < sizeof(diagTalkers)) {
              strcat(diagTalkers, tag);
              strcat(diagTalkers, " ");
            }
          }
          lineLen = 0;
        } else if (lineLen < (int)sizeof(lineBuf) - 1) {
          lineBuf[lineLen++] = c;
        }
      }
    }

    uint32_t cnt = ppsCount;
    if (cnt != ppsCountSeen) {
      uint32_t edge = ppsMicros;
      ppsCountSeen = cnt;

      // Qualify the edge before trusting it as a UTC second boundary. A
      // bouncing line, or a module configured for a 5 Hz pulse, would
      // otherwise have every edge treated as a second mark.
      static uint32_t ppsPrevEdge = 0;
      uint32_t interval = ppsPrevEdge ? (edge - ppsPrevEdge) : 0;
      ppsPrevEdge = edge;
#if GPS_DIAG
      if (interval) ppsIntervals[ppsIntIdx++ & 7] = interval;
#endif
      const bool secondBoundary = interval > 900000UL && interval < 1100000UL;
      if (secondBoundary) lastPpsMillis = millis();

      if (secondBoundary && gpsTimeTrustworthy()) {
        uint32_t sinceEdge = micros() - edge;           // microseconds
        uint32_t nmeaAge = gps.time.age();              // milliseconds
        // Only trust a sentence that demonstrably predates this edge, so the
        // edge belongs to the following UTC second.
        if (nmeaAge < 1200 && (uint64_t)nmeaAge * 1000ULL > (uint64_t)sinceEdge
            && sinceEdge < 500000UL) {
          time_t base = utcToEpoch(gps.date.year(), gps.date.month(), gps.date.day(),
                                   gps.time.hour(), gps.time.minute(), gps.time.second()) + 1;
          int64_t targetUs = (int64_t)base * 1000000LL + (int64_t)sinceEdge;
          struct timeval now;
          gettimeofday(&now, NULL);
          int64_t nowUs = (int64_t)now.tv_sec * 1000000LL + now.tv_usec;
          int64_t err = targetUs - nowUs;
          if (err > STEP_THRESHOLD_US || err < -STEP_THRESHOLD_US) {
            setClock((time_t)(targetUs / 1000000LL), (int32_t)(targetUs % 1000000LL));
          } else {
            lastSyncMillis = millis();
            everSynced = true;
          }
        }
      }
    } else if (!ppsLive() && millis() - lastNoPpsSet > 1000) {
      // No PPS: fall back to NMEA timing, accurate to a few tens of ms.
      // Note there is no "+1" here -- the old sketch added a second
      // unconditionally, so without PPS its clock ran a second fast.
      if (gpsTimeTrustworthy() && gps.time.age() < 1000) {
        uint32_t age = gps.time.age();
        time_t base = utcToEpoch(gps.date.year(), gps.date.month(), gps.date.day(),
                                 gps.time.hour(), gps.time.minute(), gps.time.second());
        int64_t targetUs = (int64_t)base * 1000000LL + (int64_t)age * 1000LL
                           + (int64_t)NMEA_LATENCY_MS * 1000LL;
        struct timeval now;
        gettimeofday(&now, NULL);
        int64_t nowUs = (int64_t)now.tv_sec * 1000000LL + now.tv_usec;
        int64_t err = targetUs - nowUs;
        if (err > NMEA_STEP_THRESHOLD_US || err < -NMEA_STEP_THRESHOLD_US) {
          setClock((time_t)(targetUs / 1000000LL), (int32_t)(targetUs % 1000000LL));
        } else {
          lastSyncMillis = millis();
          everSynced = true;
        }
        lastNoPpsSet = millis();
      }
    }

    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

// ---------------------------------------------------------------------------
// NTP
// ---------------------------------------------------------------------------
#define NTP_EPOCH_OFFSET 2208988800UL

// Stratum and root dispersion live here so the NTP replies and the status page
// can never disagree about how good this clock claims to be.
//
// Stratum 1 is a claim to be a primary reference, true only with a qualified
// 1PPS lock. On NMEA timing alone we are a second-rate source and say so,
// rather than inviting clients to trust us over a real server.
static uint8_t currentStratum() {
  if (!isSynced()) return 16;
  return ppsLive() ? 1 : 2;
}

// Our honest uncertainty, in seconds. This is what lets a client weigh us
// correctly instead of taking us at face value.
static double rootDispersion() {
  const bool synced = isSynced();
  const bool ppsLocked = synced && ppsLive();
  const uint32_t sinceSync = synced ? (millis() - lastSyncMillis) / 1000 : 0;

  double disp;
  if (!synced)        disp = 16.0;
  else if (ppsLocked) disp = 0.001 + sinceSync * 0.0001;
  else                disp = 0.050 + sinceSync * 0.001;

  // 8N1 costs 10 bits per byte, so the ceiling is baud/10 B/s. A saturated
  // link means sentences arrive seconds stale and our time is wrong by an
  // amount we cannot measure locally, so declare it generously.
  if (gpsRate >= (gpsBaud / 10) * 9 / 10) disp += 6.0;
  // Timing without a position fix means the propagation-delay correction is
  // based on an estimated location: microseconds, not nanoseconds.
  if (!gps.location.isValid()) disp += 0.001;

  return disp > 15.0 ? 15.0 : disp;
}

static inline void writeTs(uint8_t *b, const struct timeval &tv) {
  uint32_t s = (uint32_t)tv.tv_sec + NTP_EPOCH_OFFSET;
  uint32_t f = (uint32_t)((double)tv.tv_usec * (4294967296.0 / 1000000.0));
  b[0] = s >> 24; b[1] = s >> 16; b[2] = s >> 8; b[3] = s;
  b[4] = f >> 24; b[5] = f >> 16; b[6] = f >> 8; b[7] = f;
}

static void handleNTPRequest() {
  int packetSize = udp.parsePacket();
  if (packetSize < 48) return;

  // Capture arrival time before doing anything else.
  struct timeval rx;
  gettimeofday(&rx, NULL);

  uint8_t req[48];
  udp.read(req, 48);
  if ((req[0] & 0x07) != 3) return;   // only answer client-mode requests

  const bool synced = isSynced();
  uint8_t resp[48];
  memset(resp, 0, sizeof(resp));

  // Be honest about sync state. The old sketch always advertised
  // LI=0 / stratum 1, so clients trusted a clock that was seconds wrong
  // instead of ignoring it and looking elsewhere.
  const bool ppsLocked = synced && ppsLive();

  resp[0] = synced ? 0x24 : 0xE4;          // LI 0 / LI 3 (unsynchronised), VN 4, mode 4
  resp[1] = currentStratum();
  resp[2] = req[2];                        // echo poll
  resp[3] = (uint8_t)(int8_t)(ppsLocked ? -20 : -6);

  uint32_t sinceSync = synced ? (millis() - lastSyncMillis) / 1000 : 0;
  uint32_t dispSec16 = (uint32_t)(rootDispersion() * 65536.0);
  resp[8] = dispSec16 >> 24; resp[9] = dispSec16 >> 16;
  resp[10] = dispSec16 >> 8; resp[11] = dispSec16;

  const char *refid = synced ? "GPS\0" : "INIT";
  memcpy(resp + 12, refid, 4);

  struct timeval ref = rx;
  ref.tv_sec -= (time_t)sinceSync;
  writeTs(resp + 16, ref);                 // reference timestamp
  memcpy(resp + 24, req + 40, 8);          // originate = client's transmit
  writeTs(resp + 32, rx);                  // receive timestamp

  struct timeval tx;
  gettimeofday(&tx, NULL);
  writeTs(resp + 40, tx);                  // transmit timestamp

  udp.beginPacket(udp.remoteIP(), udp.remotePort());
  udp.write(resp, 48);
  udp.endPacket();
  ntpServed++;
}

// Plain-text status over UDP. `echo | nc -u <ip> 12345` and read the reply.
static void handleStatusRequest() {
  int sz = statusUdp.parsePacket();
  if (sz <= 0) return;
  uint8_t discard[16];
  statusUdp.read(discard, sizeof(discard));

  struct timeval tv;
  gettimeofday(&tv, NULL);
  char buf[700];
  int n = snprintf(buf, sizeof(buf),
                   "ip=%s up=%lus synced=%s pps=%s sats=%d gps=%luB/s baud=%lu epoch=%ld\n"
                   "fix_age=%lums loc_valid=%s year=%d\n"
                   "web=%s:%s %s\n"
                   "heap=%lu min=%lu maxblk=%lu\n"
                   "gga =%s\n"
                   "gsv =%s\n"
                   "last=%s\n",
                   currentIP().toString().c_str(),
                   (unsigned long)(millis() / 1000),
                   isSynced() ? "yes" : "NO",
                   ppsLive() ? "yes" : "no",
                   gps.satellites.isValid() ? (int)gps.satellites.value() : -1,
                   (unsigned long)gpsRate,
                   (unsigned long)gpsBaud,
                   (long)tv.tv_sec,
                   (unsigned long)gps.location.age(),
                   gps.location.isValid() ? "yes" : "no",
                   gps.date.isValid() ? gps.date.year() : 0,
                   redirectUp ? "http80" : "-", httpsSrv ? "https443" : "-", webErr,
                   // Largest free block matters as much as the total: a TLS
                   // session needs two ~16 KB contiguous buffers, so a
                   // fragmented heap fails even with plenty free.
                   (unsigned long)ESP.getFreeHeap(),
                   (unsigned long)ESP.getMinFreeHeap(),
                   (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL),
                   lastGga, lastGsv, lastSentence);
  if (n < 0) return;
  if (n > (int)sizeof(buf) - 1) n = sizeof(buf) - 1;
  statusUdp.beginPacket(statusUdp.remoteIP(), statusUdp.remotePort());
  statusUdp.write((const uint8_t *)buf, n);
  statusUdp.endPacket();
}

// ---------------------------------------------------------------------------
// Status page. Runs in its own low-priority task on core 0 so that a slow or
// half-open browser connection can never delay an NTP reply: the responder
// sits on core 1 at a higher priority and shares nothing with this but a few
// counters.
// ---------------------------------------------------------------------------

// Total satellites in view, read from field 3 of any GSV sentence.
static int satsInView() {
  const char *p = lastGsv;
  int commas = 0;
  while (*p && commas < 3) {
    if (*p == ',') commas++;
    p++;
  }
  return (commas == 3 && *p >= '0' && *p <= '9') ? atoi(p) : 0;
}

static int buildStatusJson(char *body, size_t cap) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  const bool loc = gps.location.isValid();

  int n = snprintf(
      body, cap,
      "{\"epoch\":%ld,\"ms\":%ld,\"synced\":%s,\"stratum\":%u,\"pps\":%s,"
      "\"loc\":%s,\"sats_used\":%d,\"sats_view\":%d,\"hdop\":%.2f,"
      "\"lat\":%.6f,\"lon\":%.6f,\"alt\":%.1f,\"fix_age\":%lu,"
      "\"baud\":%lu,\"rate\":%lu,\"year\":%d,\"up\":%lu,\"served\":%lu,"
      "\"disp\":%.4f,\"refid\":\"%s\",\"ip\":\"%s\",\"setup\":%s,\"ap\":%s,"
      "\"heap\":%lu,\"heapmin\":%lu,\"tls\":%s}",
      (long)tv.tv_sec, (long)(tv.tv_usec / 1000),
      isSynced() ? "true" : "false", currentStratum(),
      ppsLive() ? "true" : "false", loc ? "true" : "false",
      gps.satellites.isValid() ? (int)gps.satellites.value() : 0,
      satsInView(),
      gps.hdop.isValid() ? gps.hdop.value() / 100.0 : 0.0,
      loc ? gps.location.lat() : 0.0, loc ? gps.location.lng() : 0.0,
      gps.altitude.isValid() ? gps.altitude.meters() : 0.0,
      loc ? (unsigned long)gps.location.age() : 0UL,
      (unsigned long)gpsBaud, (unsigned long)gpsRate,
      gps.date.isValid() ? gps.date.year() : 0,
      (unsigned long)(millis() / 1000), (unsigned long)ntpServed,
      rootDispersion(), isSynced() ? "GPS" : "INIT",
      currentIP().toString().c_str(),
      settings.passwordSet ? "false" : "true",
      rescueActive ? "true" : "false",
      (unsigned long)ESP.getFreeHeap(),
      (unsigned long)ESP.getMinFreeHeap(),
      httpsSrv ? "true" : "false");
  if (n < 0) n = 0;
  if (n > (int)cap - 1) n = (int)cap - 1;
  return n;
}

// Fields arrive application/x-www-form-urlencoded, which needs no JSON parser.
static String formField(const String &body, const char *name) {
  String key = String(name) + "=";
  int p = 0;
  while (p < (int)body.length()) {
    int amp = body.indexOf('&', p);
    if (amp < 0) amp = body.length();
    if (body.substring(p, amp).startsWith(key)) {
      String v = body.substring(p + key.length(), amp);
      String out;
      out.reserve(v.length());
      for (int i = 0; i < (int)v.length(); i++) {
        char ch = v[i];
        if (ch == '+') {
          out += ' ';
        } else if (ch == '%' && i + 2 < (int)v.length()) {
          out += (char)strtol(v.substring(i + 1, i + 3).c_str(), NULL, 16);
          i += 2;
        } else {
          out += ch;
        }
      }
      return out;
    }
    p = amp + 1;
  }
  return String();
}

// ---------------------------------------------------------------------------
// Web UI over HTTPS.
//
// esp_https_server runs its own task. It is pinned to core 0 at the lowest
// priority, so a TLS handshake -- the most CPU-hungry thing this box ever does
// -- always loses to GPS parsing on core 0 and can never touch the NTP
// responder, which lives on core 1 at a higher priority.
//
// max_open_sockets is deliberately small: each TLS session costs tens of
// kilobytes of heap, and an NTP server that runs out of memory is worse than
// one without a web page.
// ---------------------------------------------------------------------------

static esp_err_t sendStr(httpd_req_t *q, const char *status, const char *type,
                         const char *body, int len = -1) {
  httpd_resp_set_status(q, status);
  httpd_resp_set_type(q, type);
  httpd_resp_set_hdr(q, "Cache-Control", "no-store");
  return httpd_resp_send(q, body, len < 0 ? HTTPD_RESP_USE_STRLEN : len);
}

static bool authed(httpd_req_t *q) {
  char cookie[200];
  if (httpd_req_get_hdr_value_str(q, "Cookie", cookie, sizeof(cookie)) != ESP_OK) return false;
  const char *p = strstr(cookie, "sid=");
  if (!p) return false;
  p += 4;
  char tok[33] = {0};
  for (int i = 0; i < 32 && p[i] && p[i] != ';' && p[i] != ' '; i++) tok[i] = p[i];
  return validSession(tok);
}

static bool readBody(httpd_req_t *q, String &out) {
  size_t total = q->content_len;
  if (total > 1024) return false;
  char buf[1025];
  size_t got = 0;
  while (got < total) {
    int r = httpd_req_recv(q, buf + got, total - got);
    if (r <= 0) return false;
    got += (size_t)r;
  }
  buf[got] = 0;
  out = buf;
  return true;
}

static esp_err_t requireAuth(httpd_req_t *q) {
  if (authed(q)) return ESP_OK;
  if (strcmp(http_method_str((enum http_method)q->method), "GET") == 0) {
    httpd_resp_set_status(q, "302 Found");
    httpd_resp_set_hdr(q, "Location", "/login");
    httpd_resp_send(q, NULL, 0);
  } else {
    sendStr(q, "401 Unauthorized", "text/plain", "Not logged in");
  }
  return ESP_FAIL;
}

// ---- handlers -------------------------------------------------------------

static esp_err_t hRoot(httpd_req_t *q) {
  httpd_resp_set_type(q, "text/html; charset=utf-8");
  httpd_resp_set_hdr(q, "Cache-Control", "no-store");
  return httpd_resp_send(q, WEB_PAGE, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t hLogin(httpd_req_t *q) {
  httpd_resp_set_type(q, "text/html; charset=utf-8");
  httpd_resp_set_hdr(q, "Cache-Control", "no-store");
  return httpd_resp_send(q, LOGIN_PAGE, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t hConfigPage(httpd_req_t *q) {
  if (requireAuth(q) != ESP_OK) return ESP_OK;
  httpd_resp_set_type(q, "text/html; charset=utf-8");
  httpd_resp_set_hdr(q, "Cache-Control", "no-store");
  return httpd_resp_send(q, CONFIG_PAGE, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t hApi(httpd_req_t *q) {
  char body[700];
  int n = buildStatusJson(body, sizeof(body));
  return sendStr(q, "200 OK", "application/json", body, n);
}

static esp_err_t hApiLogin(httpd_req_t *q) {
  String body;
  if (!readBody(q, body)) return sendStr(q, "400 Bad Request", "text/plain", "bad body");
  String u = formField(body, "user");
  String p = formField(body, "pass");

  // With no password set (fresh unit, or after a BOOT-button reset) the first
  // post here defines it, rather than shipping a default everyone knows.
  if (!settings.passwordSet) {
    if (p.length() < 8)
      return sendStr(q, "400 Bad Request", "text/plain",
                     "Password must be at least 8 characters");
    strlcpy(settings.user, u.length() ? u.c_str() : "admin", sizeof(settings.user));
    setPassword(p.c_str());
    saveSettings();
  } else if (!(u == settings.user && checkPassword(p.c_str()))) {
    vTaskDelay(pdMS_TO_TICKS(600));            // blunt the rate of guessing
    return sendStr(q, "401 Unauthorized", "text/plain", "Wrong username or password");
  }

  char tok[33];
  newSession(tok);
  char ck[96];
  snprintf(ck, sizeof(ck), "sid=%s; Path=/; HttpOnly; SameSite=Strict", tok);
  httpd_resp_set_hdr(q, "Set-Cookie", ck);
  return sendStr(q, "200 OK", "text/plain", "ok");
}

static esp_err_t hApiLogout(httpd_req_t *q) {
  if (requireAuth(q) != ESP_OK) return ESP_OK;
  dropAllSessions();
  httpd_resp_set_hdr(q, "Set-Cookie", "sid=; Path=/; Max-Age=0");
  return sendStr(q, "200 OK", "text/plain", "ok");
}

static esp_err_t hApiConfig(httpd_req_t *q) {
  if (requireAuth(q) != ESP_OK) return ESP_OK;
  char b[420];
  snprintf(b, sizeof(b),
           "{\"ssid\":\"%s\",\"dhcp\":%s,\"ip\":\"%s\",\"gw\":\"%s\",\"mask\":\"%s\","
           "\"dns1\":\"%s\",\"dns2\":\"%s\",\"host\":\"%s\",\"user\":\"%s\"}",
           settings.ssid, settings.dhcp ? "true" : "false",
           IPAddress(settings.ip).toString().c_str(),
           IPAddress(settings.gw).toString().c_str(),
           IPAddress(settings.mask).toString().c_str(),
           IPAddress(settings.dns1).toString().c_str(),
           IPAddress(settings.dns2).toString().c_str(),
           settings.host, settings.user);
  return sendStr(q, "200 OK", "application/json", b);
}

// Scanning briefly takes the radio off the air, so the result is cached and
// the NTP responder is never made to wait on it.
static esp_err_t hApiScan(httpd_req_t *q) {
  if (requireAuth(q) != ESP_OK) return ESP_OK;
  static uint32_t lastScan = 0;
  static String cached;
  if (cached.length() == 0 || millis() - lastScan > 20000) {
    int n = WiFi.scanNetworks(false, true);
    String j = "[";
    for (int i = 0; i < n && i < 25; i++) {
      if (i) j += ',';
      String s = WiFi.SSID(i);
      s.replace("\\", "\\\\");
      s.replace("\"", "\\\"");
      j += "{\"ssid\":\"" + s + "\",\"rssi\":" + WiFi.RSSI(i) +
           ",\"open\":" + (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "true" : "false") + "}";
    }
    j += "]";
    WiFi.scanDelete();
    cached = j;
    lastScan = millis();
  }
  return sendStr(q, "200 OK", "application/json", cached.c_str());
}

static esp_err_t hApiNet(httpd_req_t *q) {
  if (requireAuth(q) != ESP_OK) return ESP_OK;
  String body;
  if (!readBody(q, body)) return sendStr(q, "400 Bad Request", "text/plain", "bad body");

  Settings next = settings;
  String s = formField(body, "ssid");
  String p = formField(body, "pass");
  String h = formField(body, "host");
  if (s.length()) strlcpy(next.ssid, s.c_str(), sizeof(next.ssid));
  if (p.length()) strlcpy(next.pass, p.c_str(), sizeof(next.pass));   // blank keeps current
  if (h.length()) strlcpy(next.host, h.c_str(), sizeof(next.host));
  next.dhcp = formField(body, "dhcp") == "1";
  if (!next.dhcp) {
    IPAddress a;
    if (a.fromString(formField(body, "ip"))) next.ip = (uint32_t)a;
    if (a.fromString(formField(body, "gw"))) next.gw = (uint32_t)a;
    if (a.fromString(formField(body, "mask"))) next.mask = (uint32_t)a;
    if (a.fromString(formField(body, "dns1"))) next.dns1 = (uint32_t)a;
    if (a.fromString(formField(body, "dns2"))) next.dns2 = (uint32_t)a;
  }
  beginTrial(next);
  sendStr(q, "200 OK", "text/plain", "rebooting");
  vTaskDelay(pdMS_TO_TICKS(400));
  ESP.restart();
  return ESP_OK;
}

static esp_err_t hApiPass(httpd_req_t *q) {
  if (requireAuth(q) != ESP_OK) return ESP_OK;
  String body;
  if (!readBody(q, body)) return sendStr(q, "400 Bad Request", "text/plain", "bad body");
  String cur = formField(body, "current");
  String nw = formField(body, "newpass");
  if (!checkPassword(cur.c_str())) {
    vTaskDelay(pdMS_TO_TICKS(600));
    return sendStr(q, "403 Forbidden", "text/plain", "Current password is wrong");
  }
  if (nw.length() < 8)
    return sendStr(q, "400 Bad Request", "text/plain",
                   "New password must be at least 8 characters");
  setPassword(nw.c_str());
  saveSettings();
  dropAllSessions();              // force every other session to log in again
  httpd_resp_set_hdr(q, "Set-Cookie", "sid=; Path=/; Max-Age=0");
  return sendStr(q, "200 OK", "text/plain", "ok");
}

static esp_err_t hApiReboot(httpd_req_t *q) {
  if (requireAuth(q) != ESP_OK) return ESP_OK;
  sendStr(q, "200 OK", "text/plain", "rebooting");
  vTaskDelay(pdMS_TO_TICKS(400));
  ESP.restart();
  return ESP_OK;
}

// Everything arriving on port 80 is sent to the same path over TLS. Uses the
// Host header so it works by name or by address.
static void serveRedirect(WiFiClient &c) {
  c.setTimeout(1200);
  String line = c.readStringUntil('\n');
  String path = "/";
  int s1 = line.indexOf(' ');
  int s2 = line.indexOf(' ', s1 + 1);
  if (s1 >= 0 && s2 > s1) path = line.substring(s1 + 1, s2);

  String host;
  uint32_t t0 = millis();
  while (millis() - t0 < 1200) {
    String h = c.readStringUntil('\n');
    if (h.length() <= 1) break;
    String lower = h;
    lower.toLowerCase();
    if (lower.startsWith("host:")) {
      host = h.substring(5);
      host.trim();
      int colon = host.indexOf(':');
      if (colon >= 0) host = host.substring(0, colon);   // drop any :80
    }
  }
  if (host.length() == 0) host = currentIP().toString();

  // Only ever runs in station mode. In the setup AP the single httpd instance
  // serves the UI on port 80 itself, so this listener is not started.
  c.printf("HTTP/1.1 301 Moved Permanently\r\nLocation: https://%s%s\r\n"
           "Content-Length: 0\r\nConnection: close\r\n\r\n",
           host.c_str(), path.c_str());
  c.flush();
  c.stop();
}

// Catch-all for the setup AP. Phones and laptops fetch a known URL after
// joining a network and expect a specific reply; anything else -- such as this
// redirect -- is what makes them pop the "sign in to network" sheet.
static esp_err_t hPortal(httpd_req_t *q) {
  char loc[64];
  snprintf(loc, sizeof(loc), "http://%s/", WiFi.softAPIP().toString().c_str());
  httpd_resp_set_status(q, "302 Found");
  httpd_resp_set_hdr(q, "Location", loc);
  return httpd_resp_send(q, NULL, 0);
}

static void redirectTask(void *) {
  for (;;) {
    if (!otaInProgress) {
      if (dnsUp) dnsServer.processNextRequest();
      if (redirectUp) {
        WiFiClient c = redirectSrv.available();
        if (c) serveRedirect(c);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(dnsUp ? 5 : 25));
  }
}

// ---- server lifecycle -----------------------------------------------------

struct Route {
  const char *uri;
  httpd_method_t method;
  esp_err_t (*fn)(httpd_req_t *);
};

static const Route ROUTES[] = {
  {"/", HTTP_GET, hRoot},
  {"/login", HTTP_GET, hLogin},
  {"/config", HTTP_GET, hConfigPage},
  {"/api", HTTP_GET, hApi},
  {"/api/config", HTTP_GET, hApiConfig},
  {"/api/scan", HTTP_GET, hApiScan},
  {"/api/login", HTTP_POST, hApiLogin},
  {"/api/logout", HTTP_POST, hApiLogout},
  {"/api/net", HTTP_POST, hApiNet},
  {"/api/pass", HTTP_POST, hApiPass},
  {"/api/reboot", HTTP_POST, hApiReboot},
};

// Which mode the servers were last started in, so a switch between station
// and setup-AP can be noticed and acted on.
static bool webIsAp = false;

static void startWebServers() {
  if (httpsSrv || httpSrv) return;
  webErr[0] = 0;
  webIsAp = rescueActive;

  // Setup AP: one plain httpd on port 80 carrying the whole UI. The
  // certificate cannot name 192.168.4.1, so TLS here would only produce a
  // warning on a device that is not configured yet; the AP is WPA2, so the
  // link is encrypted regardless. Only one httpd will start on this chip, so
  // it is this one or the TLS one, never both.
  if (webIsAp) {
    httpd_config_t h = HTTPD_DEFAULT_CONFIG();
    h.server_port = 80;
    h.max_open_sockets = 4;
    h.max_uri_handlers = sizeof(ROUTES) / sizeof(ROUTES[0]) + 4;
    h.stack_size = 8192;
    h.core_id = 0;
    h.task_priority = 1;
    h.lru_purge_enable = true;
    h.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t e = httpd_start(&httpSrv, &h);
    if (e != ESP_OK) {
      httpSrv = NULL;
      snprintf(webErr, sizeof(webErr), "portal80=%s", esp_err_to_name(e));
      return;
    }
    // "/" is the setup page here, not the clock. Exact routes are registered
    // before the wildcard so they win the match.
    httpd_uri_t root = {"/", HTTP_GET, hLogin, NULL};
    httpd_register_uri_handler(httpSrv, &root);
    for (unsigned i = 0; i < sizeof(ROUTES) / sizeof(ROUTES[0]); i++) {
      if (strcmp(ROUTES[i].uri, "/") == 0) continue;
      httpd_uri_t u = {ROUTES[i].uri, ROUTES[i].method, ROUTES[i].fn, NULL};
      httpd_register_uri_handler(httpSrv, &u);
    }
    httpd_uri_t any = {"/*", HTTP_GET, hPortal, NULL};
    httpd_register_uri_handler(httpSrv, &any);
    DEBUG_PRINTLN("Captive portal serving on port 80");
    return;
  }

  httpd_ssl_config_t s = HTTPD_SSL_CONFIG_DEFAULT();
  s.servercert = (const uint8_t *)SERVER_CERT_PEM;
  s.servercert_len = strlen(SERVER_CERT_PEM) + 1;
  s.prvtkey_pem = (const uint8_t *)SERVER_KEY_PEM;
  s.prvtkey_len = strlen(SERVER_KEY_PEM) + 1;
  s.httpd.max_uri_handlers = sizeof(ROUTES) / sizeof(ROUTES[0]) + 2;
  // MUST be 1, and this is the whole reason why.
  //
  // An mbedTLS session costs about 44 KB here; after the first one the largest
  // free block is ~35 KB, so a second session can never be allocated. With
  // more than one socket, httpd accepts the second TCP connection and only
  // then does esp_tls fail to create the session. A browser retries at once,
  // so the board sits in a tight accept-fail loop -- measured at roughly 25
  // failures per second -- which starves core 0 and takes the entire device
  // off the network: no web, no NTP, not even ICMP. Observed directly: the
  // board came back the instant the browser tab was closed.
  //
  // With one socket httpd never attempts a second session, so the loop cannot
  // start. The second browser simply waits; webpage.h times its polls out and
  // explains that the board serves one browser at a time.
  s.httpd.max_open_sockets = 1;
  s.httpd.stack_size = 10240;
  s.httpd.core_id = 0;               // never core 1: that is the NTP responder
  s.httpd.task_priority = 1;         // below the GPS parser
  s.httpd.lru_purge_enable = true;
  s.httpd.recv_wait_timeout = 5;
  s.httpd.send_wait_timeout = 5;

  esp_err_t se = httpd_ssl_start(&httpsSrv, &s);
  if (se != ESP_OK) {
    httpsSrv = NULL;
    snprintf(webErr + strlen(webErr), sizeof(webErr) - strlen(webErr),
             " https=%s", esp_err_to_name(se));
    DEBUG_PRINT("HTTPS failed: ");
    DEBUG_PRINTLN(esp_err_to_name(se));
    return;
  }
  for (unsigned i = 0; i < sizeof(ROUTES) / sizeof(ROUTES[0]); i++) {
    httpd_uri_t u = {ROUTES[i].uri, ROUTES[i].method, ROUTES[i].fn, NULL};
    httpd_register_uri_handler(httpsSrv, &u);
  }
  DEBUG_PRINTLN("HTTPS listening on 443");

  redirectSrv.begin();
  redirectSrv.setNoDelay(true);
  redirectUp = true;
  DEBUG_PRINTLN("HTTP 80 redirecting to HTTPS");
}

static void stopWebServers() {
  redirectUp = false;
  redirectSrv.end();
  if (httpSrv) {
    httpd_stop(httpSrv);
    httpSrv = NULL;
  }
  if (httpsSrv) {
    httpd_ssl_stop(httpsSrv);
    httpsSrv = NULL;
  }
}

// Station mode and setup-AP mode need different servers on different ports,
// so a switch between them has to tear down and rebuild.
static void maintainWebMode() {
  if (rescueActive != webIsAp) {
    DEBUG_PRINTLN(rescueActive ? "Switching web UI to captive portal"
                               : "Switching web UI back to HTTPS");
    stopWebServers();
    startWebServers();
  }
}

static void ntpTask(void *) {
  for (;;) {
    ntpHeartbeat++;
    if (!otaInProgress && udpStarted) {
      // Drain everything queued, then yield briefly. The old sketch slept
      // 100 ms between polls, which alone put up to 100 ms of error and
      // jitter into every reply.
      for (int i = 0; i < 8; i++) handleNTPRequest();
      handleStatusRequest();
    }
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

// ---------------------------------------------------------------------------
// Setup / supervision
// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(200);
  DEBUG_PRINTLN();
  DEBUG_PRINTLN("GPS NTP server starting");

  // The Bluetooth controller's DRAM is already released by the core here --
  // measured: calling esp_bt_controller_mem_release() changes neither the free
  // heap nor the largest free block. Left out deliberately; see NOTES.md for
  // the measurement and for why one TLS session is the ceiling on this chip.

  pinMode(RECOVERY_PIN, INPUT_PULLUP);
  loadSettings();
  readTrialFlag();
  if (trialActive) DEBUG_PRINTLN("Network settings are on trial this boot");

#if FORCE_SETUP_AP
  startRescueAP();
#else
  initNetwork();
#endif

  // Decide the trial before doing anything else. If the new settings did not
  // get us onto a network, put the old ones back and reboot -- otherwise a
  // single typo in the config form would strand the board for good.
  if (trialActive) {
    if (netUp()) {
      commitTrial();
      DEBUG_PRINTLN("New network settings confirmed");
    } else {
      DEBUG_PRINTLN("New network settings failed -- restoring previous and rebooting");
      rollbackTrial();
      delay(250);
      ESP.restart();
    }
  }

  maintainUdp();
  initOTA();

  DEBUG_PRINT("MAC: ");
  DEBUG_PRINTLN(usingWiFi ? WiFi.macAddress() : ETH.macAddress());

  initGPS();
  configureGps();
#if GPS_DIAG
  scanPpsPins();
#endif
  initPPS();

  // NTP on core 1, away from the WiFi/LwIP stack and the GPS parser on core 0.
  // The old sketch pinned both workers to core 0, so a stalled GPS task took
  // the NTP responder down with it.
  xTaskCreatePinnedToCore(gpsTask, "GPSTask", 4096, NULL, 2, &gpsTaskHandle, 0);
  xTaskCreatePinnedToCore(ntpTask, "NTPTask", 4096, NULL, 3, &ntpTaskHandle, 1);

  // Web UI last. esp_https_server runs its own task, configured in
  // startWebServers() for core 0 at the lowest priority, so it must always
  // lose to GPS parsing and can never reach the NTP responder on core 1.
  startWebServers();
  xTaskCreatePinnedToCore(redirectTask, "Redirect", 3072, NULL, 1, NULL, 0);
}

// Hold BOOT for 5 s to clear the admin password. Physical access only: any
// remote reset would simply be a way around the login.
static void checkRecoveryButton() {
  static uint32_t downSince = 0;
  if (digitalRead(RECOVERY_PIN) == LOW) {
    if (downSince == 0) {
      downSince = millis();
    } else if (millis() - downSince > RECOVERY_HOLD_MS) {
      clearAdminPassword();
      dropAllSessions();
      DEBUG_PRINTLN("BOOT held -- admin password cleared, set a new one in the web UI");
      downSince = 0;
    }
  } else {
    downSince = 0;
  }
}

void loop() {
  if (otaStarted) ArduinoOTA.handle();
  checkRecoveryButton();

  static uint32_t lastCheck = 0;
  static uint32_t lastGpsHb = 0, lastNtpHb = 0, lastHbTime = 0;
  static uint32_t lastReport = 0;

  if (millis() - lastCheck < 1000) {
    delay(10);
    return;
  }
  lastCheck = millis();

  // Sample the GPS link rate once a second; handleNTPRequest() uses it to set
  // an honest root dispersion.
  gpsRate = gpsBytes;
  gpsBytes = 0;

  // If the NMEA stream goes quiet the ESP32 and the module have almost
  // certainly ended up on different baud rates. Walk between them rather than
  // sitting mute until someone fetches a USB cable.
  if (lastSentenceMillis && millis() - lastSentenceMillis > 15000) {
    gpsBaud = (gpsBaud == GPS_TARGET_BAUD) ? GPSBaud : GPS_TARGET_BAUD;
    DEBUG_PRINT("No NMEA for 15 s -- retrying GPS link at ");
    DEBUG_PRINTLN(gpsBaud);
    gpsSerial.updateBaudRate(gpsBaud);
    lastSentenceMillis = millis();
    if (gpsBaud == GPSBaud) configureGps();   // back at default: reapply config
  }

  maintainWebMode();

  if (netUp()) {
    netDownSince = 0;
    if (!rescueActive) everConnected = true;
    maintainUdp();
    if (!otaStarted) initOTA();
  } else {
    if (netDownSince == 0) {
      netDownSince = millis();
      DEBUG_PRINTLN("Network down -- reconnecting");
    }
    udpStarted = false;
    boundIP = IPAddress(0, 0, 0, 0);
    if (usingWiFi) {
      WiFi.reconnect();
    } else if (millis() - netDownSince > 20000) {
      // Ethernet has not come back; try WiFi so the box stays reachable.
      DEBUG_PRINTLN("Ethernet still down -- bringing up WiFi");
      startWiFi();
    }
    if (!everConnected && millis() - netDownSince > 120000) {
      // Never joined since boot: a reboot will not help, so stay reachable.
      startRescueAP();
    } else if (everConnected && millis() - netDownSince > NET_DEAD_RESTART_MS) {
      // It worked earlier, so this is likely transient -- a reboot is worth it.
      DEBUG_PRINTLN("Network dead too long -- restarting");
      delay(100);
      ESP.restart();
    }
  }

  // Watchdog on the worker tasks: if either stops making progress, reboot
  // rather than sit there pingable but useless.
  if (!otaInProgress) {
    if (gpsHeartbeat != lastGpsHb || ntpHeartbeat != lastNtpHb) {
      lastGpsHb = gpsHeartbeat;
      lastNtpHb = ntpHeartbeat;
      lastHbTime = millis();
    } else if (lastHbTime && millis() - lastHbTime > TASK_STALL_RESTART_MS) {
      DEBUG_PRINTLN("Worker task stalled -- restarting");
      delay(100);
      ESP.restart();
    }
  }

  if (millis() - lastReport > 10000) {
    lastReport = millis();
    struct timeval tv;
    gettimeofday(&tv, NULL);
    DEBUG_PRINT("ip=");
    DEBUG_PRINT(currentIP());
    DEBUG_PRINT(" link=");
    DEBUG_PRINT(netUp() ? "up" : "down");
    DEBUG_PRINT(" pps=");
    DEBUG_PRINT(ppsLive() ? "yes" : "no");
    DEBUG_PRINT(" sats=");
    DEBUG_PRINT(gps.satellites.isValid() ? (int)gps.satellites.value() : -1);
    DEBUG_PRINT(" synced=");
    DEBUG_PRINT(isSynced() ? "yes" : "NO");
    DEBUG_PRINT(" epoch=");
    DEBUG_PRINTLN((long)tv.tv_sec);
#if GPS_DIAG
    // 9600 8N1 carries 960 bytes/s. If this sits at the ceiling, the module's
    // own output queue is backed up and every sentence arrives late.
    Serial.printf("DIAG: gps=%lu B/s (ceiling 960)  age=%lums  sentences: %s\n",
                  (unsigned long)gpsRate, (unsigned long)gps.time.age(), diagTalkers);
    Serial.printf("DIAG: last=%s\n", lastSentence);
    // GSV fields after the first three: PRN, elevation, azimuth, SNR per sat.
    // SNR blank or 0 across the board means we are hearing nothing at all.
    Serial.printf("DIAG: gsv =%s\n", lastGsv);
    Serial.printf("DIAG: pps intervals us: %lu %lu %lu %lu %lu %lu %lu %lu\n",
                  (unsigned long)ppsIntervals[0], (unsigned long)ppsIntervals[1],
                  (unsigned long)ppsIntervals[2], (unsigned long)ppsIntervals[3],
                  (unsigned long)ppsIntervals[4], (unsigned long)ppsIntervals[5],
                  (unsigned long)ppsIntervals[6], (unsigned long)ppsIntervals[7]);
#endif
  }
}
