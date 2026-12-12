#pragma once

// Persistent settings in NVS, plus admin authentication.
//
// Everything site-specific lives here at runtime rather than in the firmware
// image, so the same build runs on any unit and nothing secret is compiled in.
// credentials.h is only used to seed first boot.

#include <Preferences.h>
#include <WiFi.h>
#include <SHA2Builder.h>
#include <PBKDF2_HMACBuilder.h>

// A parsed HTTP request. Declared here rather than in the .ino because the
// Arduino preprocessor inserts function prototypes above everything in the
// sketch, so a type used in a signature must already exist in a header.
struct Req {
  String method, path, body, cookie;
  int contentLength = 0;
  bool authed = false;
};

struct Settings {
  char ssid[33] = "";
  char pass[65] = "";
  bool dhcp = false;
  uint32_t ip = 0, gw = 0, mask = 0, dns1 = 0, dns2 = 0;
  char host[32] = "ntp-gps-esp32";

  char user[33] = "admin";
  uint8_t salt[16] = {0};
  uint8_t hash[32] = {0};
  bool passwordSet = false;
};

static Settings settings;
static Preferences prefs;

// ---------------------------------------------------------------------------
// Password hashing: PBKDF2-HMAC-SHA256, 20000 iterations over a 16-byte random
// salt. A plain salted hash would be fast enough to brute-force offline if the
// NVS partition were ever read off the flash; the iteration count makes each
// guess cost real time. 20000 takes well under a second on an ESP32, which is
// fine for a login that happens occasionally.
// ---------------------------------------------------------------------------
#define PBKDF2_ITERATIONS 20000

static void hashPassword(const uint8_t *salt, const char *pw, uint8_t out[32]) {
  SHA2Builder sha256(32);
  PBKDF2_HMACBuilder kdf(&sha256);
  kdf.setPassword((const uint8_t *)pw, strlen(pw));
  kdf.setSalt(salt, 16);
  kdf.setIterations(PBKDF2_ITERATIONS);
  kdf.begin();
  kdf.calculate();
  kdf.getBytes(out);
}

// Constant-time compare, so a timing difference cannot leak the hash.
static bool constEq(const uint8_t *a, const uint8_t *b, size_t n) {
  uint8_t d = 0;
  for (size_t i = 0; i < n; i++) d |= a[i] ^ b[i];
  return d == 0;
}

static bool checkPassword(const char *pw) {
  if (!settings.passwordSet) return false;
  uint8_t h[32];
  hashPassword(settings.salt, pw, h);
  return constEq(h, settings.hash, 32);
}

static void setPassword(const char *pw) {
  esp_fill_random(settings.salt, sizeof(settings.salt));
  hashPassword(settings.salt, pw, settings.hash);
  settings.passwordSet = true;
}

// ---------------------------------------------------------------------------
// Load / save
// ---------------------------------------------------------------------------
static void saveSettings() {
  prefs.begin("ntpcfg", false);
  prefs.putBytes("s", &settings, sizeof(settings));
  prefs.end();
}

static void clearAdminPassword() {
  settings.passwordSet = false;
  memset(settings.hash, 0, sizeof(settings.hash));
  memset(settings.salt, 0, sizeof(settings.salt));
  strcpy(settings.user, "admin");
  saveSettings();
}

// Seed first boot from credentials.h so an already-deployed unit keeps working
// after the update: same WiFi, same address, and the admin password starts as
// the OTA password, which the owner already holds. No shipped default.
static void loadSettings() {
  prefs.begin("ntpcfg", true);
  size_t n = prefs.getBytesLength("s");
  if (n == sizeof(settings)) {
    prefs.getBytes("s", &settings, sizeof(settings));
    prefs.end();
    return;
  }
  prefs.end();

  strlcpy(settings.ssid, ssid, sizeof(settings.ssid));
  strlcpy(settings.pass, password, sizeof(settings.pass));
  strlcpy(settings.host, OTA_HOSTNAME, sizeof(settings.host));
  settings.dhcp = false;
  settings.ip = (uint32_t)local_IP;
  settings.gw = (uint32_t)gateway;
  settings.mask = (uint32_t)subnet;
  settings.dns1 = (uint32_t)primaryDNS;
  settings.dns2 = (uint32_t)secondaryDNS;
  setPassword(OTA_PASSWORD);
  saveSettings();
}

// ---------------------------------------------------------------------------
// Trial / rollback.
//
// Changing WiFi settings over the network is the one operation that can lock
// the owner out of their own device. New settings are therefore written as a
// trial: the previous working set is kept, and if the board cannot get onto
// the network with the new ones it restores the old and reboots.
// ---------------------------------------------------------------------------
static bool trialActive = false;

static void beginTrial(const Settings &next) {
  prefs.begin("ntpcfg", false);
  prefs.putBytes("prev", &settings, sizeof(settings));   // known-good
  prefs.putBool("trial", true);
  prefs.putBytes("s", &next, sizeof(next));
  prefs.end();
  settings = next;
}

static void commitTrial() {
  if (!trialActive) return;
  prefs.begin("ntpcfg", false);
  prefs.putBool("trial", false);
  prefs.end();
  trialActive = false;
}

// Returns true if a previous known-good set was restored.
static bool rollbackTrial() {
  Settings prev;
  prefs.begin("ntpcfg", false);
  bool ok = prefs.getBytesLength("prev") == sizeof(prev) &&
            prefs.getBytes("prev", &prev, sizeof(prev)) == sizeof(prev);
  if (ok) prefs.putBytes("s", &prev, sizeof(prev));
  prefs.putBool("trial", false);
  prefs.end();
  if (ok) settings = prev;
  trialActive = false;
  return ok;
}

static void readTrialFlag() {
  prefs.begin("ntpcfg", true);
  trialActive = prefs.getBool("trial", false);
  prefs.end();
}

// ---------------------------------------------------------------------------
// Sessions. A login exchanges the password for a random token held only in
// RAM, so tokens die on reboot and nothing derived from the password is
// stored or sent again.
// ---------------------------------------------------------------------------
#define SESSION_SLOTS 4
#define SESSION_TTL_MS (8UL * 3600UL * 1000UL)

struct Session {
  char token[33] = "";
  uint32_t expires = 0;
};
static Session sessions[SESSION_SLOTS];

static void newSession(char out[33]) {
  static const char hex[] = "0123456789abcdef";
  uint8_t raw[16];
  esp_fill_random(raw, sizeof(raw));
  for (int i = 0; i < 16; i++) {
    out[i * 2] = hex[raw[i] >> 4];
    out[i * 2 + 1] = hex[raw[i] & 15];
  }
  out[32] = 0;

  int slot = 0;
  uint32_t oldest = UINT32_MAX;
  for (int i = 0; i < SESSION_SLOTS; i++) {
    if (sessions[i].token[0] == 0) { slot = i; break; }
    if (sessions[i].expires < oldest) { oldest = sessions[i].expires; slot = i; }
  }
  strcpy(sessions[slot].token, out);
  sessions[slot].expires = millis() + SESSION_TTL_MS;
}

static bool validSession(const char *token) {
  if (!token || strlen(token) != 32) return false;
  for (int i = 0; i < SESSION_SLOTS; i++) {
    if (sessions[i].token[0] && (int32_t)(sessions[i].expires - millis()) > 0 &&
        constEq((const uint8_t *)sessions[i].token, (const uint8_t *)token, 32)) {
      return true;
    }
  }
  return false;
}

static void dropAllSessions() {
  for (int i = 0; i < SESSION_SLOTS; i++) sessions[i].token[0] = 0;
}
