/*
  ESP32 BLE Air Suspension Controller - TARGET MODE

  Firmware updates: the app downloads firmware.bin (built by GitHub
  Actions) on the phone and streams it here over BLE (FWBEGIN / raw
  chunks / FWEND); the ESP32 flashes itself and reboots. Integrity is
  checked by size and MD5, and (fw 2.5.0) the image must carry an
  ECDSA P-256 signature from the build's signing key — the public half is
  compiled in below, so only firmware built by this repo's CI installs.
  ArduinoOTA (IDE network port, via OTA:1 + Wi-Fi credentials stored
  in NVS) remains as a rescue path only, password = the pairing PIN.

  Pairing (fw 2.5.0): every write needs an encrypted, authenticated (PIN)
  Bluetooth link. Readings stay public (the advertisement and the read /
  notify characteristics). See the SECURITY section below.
*/
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <Arduino.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WiFiUdp.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_system.h>
#include <esp_random.h>
#include <sys/time.h>
#include <BLESecurity.h>
#include "mbedtls/sha256.h"
#include "mbedtls/pk.h"
#include "host/ble_store.h"

#if !defined(CONFIG_NIMBLE_ENABLED)
#error "The pairing code reads NimBLE connection descriptors: build for the ESP32-S3 (NimBLE core)"
#endif

#define FW_VERSION "2.5.3"

BLEServer* pServer = NULL;
BLECharacteristic* pCharLeft = NULL;
BLECharacteristic* pCharRight = NULL;
BLECharacteristic* pCharTank = NULL;
BLECharacteristic* pCharCmd = NULL;
BLECharacteristic* pCharGraph = NULL;
BLECharacteristic* pCharOtaStatus = NULL;
BLECharacteristic* pCharVersion = NULL;
BLECharacteristic* pCharFwData = NULL;
BLECharacteristic* pCharMode = NULL;
BLECharacteristic* pCharSecurity = NULL;

// Wi-Fi credentials live in NVS, set from the app via WIFI: command.
// Only used for the ArduinoOTA rescue path.
Preferences prefs;
String wifiSsid = "";
String wifiPass = "";

// ArduinoOTA rescue mode state
bool otaMode = false;
bool otaWifiConnected = false;
bool otaUpdateStarted = false;
unsigned long otaStartTime = 0;
unsigned long otaConnectedTime = 0;

// BLE firmware transfer state
volatile bool fwReceiving = false;
size_t fwExpectedSize = 0;
size_t fwReceived = 0;
uint32_t fwChunkCount = 0;
unsigned long fwLastChunkTime = 0;
#define FW_ACK_EVERY 64   // chunks per FWACK (must match the app)

bool deviceConnected = false;      // at least one client connected
bool oldDeviceConnected = false;
// fw 2.4.0: up to MAX_CONN clients at once (the phone app + the truck's dash
// screen), so the screen never locks the phone out. connCount is changed only
// in the BLE task; loop() reads it.
const int MAX_CONN = 3;
volatile int connCount = 0;
int lastConnCount = 0;

// State Tracking (-1 means no sensor / no reading)
int leftPsi = -1;
int rightPsi = -1;
int tankPsi = -1;
int targetLeftPsi = 0;
int targetRightPsi = 0;

enum ControlState {
  IDLE,
  FILLING,
  DEFLATING
};

ControlState leftState = IDLE;
ControlState rightState = IDLE;

bool commandReceived = false; // Solenoids stay off until user sends SET

// ---- STATUS BROADCAST (fw 2.4.0) ----
// The live readings ride in the BLE scan response as manufacturer data, so
// a nearby screen can show them WITHOUT connecting (the truck dash screen
// does). Layout (14 bytes after the AD header): FF FF (company id 0xFFFF,
// "no company" / private use), 'A' 'B', layout version 1, left psi, right
// psi, tank psi (0-150, 255 = no sensor), mode (0 TOW, 1 DAILY), daily
// status (0 OK, 1 FILL, 2 DEFL, 3 LOWTANK, 4 LOWBAGS, 5 LEAK), daily target, flags
// (bit0 air-down running, bit1 TOW adjustment running, bit2 firmware
// transfer, bit3 a client is connected), TOW target left, TOW target right.
// fw 2.4.3: the essentials ALSO ride in the main advertisement, because a scan
// response needs a request/reply exchange that a screen at the edge of range
// mostly loses (on the truck's own dash, -88..-97 dBm to the under-bed box, the
// screen heard the name every few seconds and the readings every few minutes). Main advert = flags + service UUID +
// a 10-byte AD: FF FF, 'a' (short layout), left, right, tank psi, packed
// (bit7 DAILY, bits4-6 daily status, bits0-3 flags), daily target. 31 bytes
// exactly, so the name moves to the scan response (Web Bluetooth's picker
// still matches the service UUID in the main advert; saved devices reconnect
// by their stored name). The scan response keeps the full 16-byte layout.
uint8_t dailyStatusCode = 0;
uint8_t lastBroadcast[16];
bool broadcastSet = false;
unsigned long lastBroadcastMs = 0;

// ---- DRIVE MODES ----
// TOW: manual SET control (original behavior).
// DAILY: the controller autonomously holds the bags at dailyTargetPsi,
// with or without a phone connected, and persists across reboots.
enum DriveMode { MODE_TOW = 0, MODE_DAILY = 1 };
DriveMode driveMode = MODE_TOW;
int dailyTargetPsi = 10;                        // DTGT: command, NVS-persisted
const int DAILY_MIN_PSI = 5;                    // critical floor — fill below this no matter what
const int DAILY_FILL_HYST = 2;                  // refill when psi <= target - hyst
const int DAILY_DEFL_HYST = 3;                  // deflate when psi >= target + hyst
const int TANK_FILL_MARGIN = 3;                 // tank must exceed target by this for air to flow
const unsigned long DAILY_FILL_MAX_MS = 30000;  // cap a fill attempt — a burst line can't drain the tank
const unsigned long DAILY_COOLDOWN_MS = 45000;  // wait between capped attempts
// Road bumps spike bag pressure for well under a second; acting on a single
// out-of-band reading makes the valves hunt the whole drive. A condition
// must persist before a valve opens, and after any valve closes the lines
// get time to settle before the next decision.
const unsigned long DAILY_SUSTAIN_MS = 5000;    // out-of-band must persist this long
const unsigned long DAILY_SETTLE_MS = 10000;    // hold-off after any daily valve closes
// fw 2.5.2 leak guard: a bag that a full fill attempt can't raise has a leak (or
// a burst line). Without a stop it was retried every ~75 s forever, draining the
// tank and running the compressor non-stop. After DAILY_FILL_MAX_FAILS capped
// attempts in a row that each gained less than DAILY_FILL_MIN_GAIN psi, that
// side stops filling and the status reads LEAK. It fills again on its own once
// its pressure rises DAILY_LEAK_RESUME_PSI above where it stopped (bag fixed and
// aired up by hand), on any mode or target command, or after a reboot.
const int DAILY_FILL_MAX_FAILS = 3;
const int DAILY_FILL_MIN_GAIN = 1;
const int DAILY_LEAK_RESUME_PSI = 2;
int dailyFillFails[2] = {0, 0};                 // [0] left, [1] right
bool dailyFillStopped[2] = {false, false};
int dailyStopPsi[2] = {0, 0};

bool dailyFillingL = false, dailyFillingR = false;
bool dailyDeflatingL = false, dailyDeflatingR = false;
unsigned long dailyFillStartL = 0, dailyFillStartR = 0;
unsigned long dailyCooldownL = 0, dailyCooldownR = 0;
int dailyFillFromL = 0, dailyFillFromR = 0;
int dailyDeflFromL = 0, dailyDeflFromR = 0;
unsigned long dailyHighSinceL = 0, dailyLowSinceL = 0;  // when psi went (and stayed) out of band
unsigned long dailyHighSinceR = 0, dailyLowSinceR = 0;
unsigned long dailySettleUntil = 0;
unsigned long lastDailyCheck = 0;
unsigned int histWriteErrors = 0;   // failed history appends (INFO exposes)
String modeStatusValue = "";
String lastDailyWarn = "";
unsigned long dumpStartMs = 0;

// TOW-mode transition tracking (for the event log)
ControlState prevLeftState = IDLE, prevRightState = IDLE;
unsigned long towStartMsL = 0, towStartMsR = 0;
int towFromPsiL = 0, towFromPsiR = 0;

// ---- FULL AIR-DOWN (DRAIN) ----
// There is no tank dump valve: the only way out of the tank is THROUGH
// a bag circuit (in-valve -> bag -> out-valve -> atmosphere). Sequence:
// vent both bags, then pass-through-bleed the tank one side at a time,
// alternating sides every 30s so coils cool and wear is shared. Valves
// switch staggered 300ms so solenoid inrush never stacks; never more
// than two solenoids energized. Hard time caps.
enum DrainPhase { DRAIN_OFF = 0, DRAIN_BAGS, DRAIN_TANK };
DrainPhase drainPhase = DRAIN_OFF;
bool drainSideRight = false;
unsigned long drainStartMs = 0;
unsigned long drainPhaseMs = 0;
unsigned long drainSwapMs = 0;
unsigned long lastDrainCheck = 0;
const unsigned long DRAIN_BAGS_MAX_MS = 120000; // 2 min cap
const unsigned long DRAIN_TANK_MAX_MS = 600000; // 10 min cap (pass-through is slow)
const unsigned long DRAIN_SWAP_MS = 30000;      // alternate sides every 30s
const int DRAIN_DONE_PSI = 2;

// Graph Logging Variables
unsigned long bootTimestamp = 0;
bool timeSet = false;
bool isStreamingGraph = false;
File streamingFile;
unsigned long lastLogUpdate = 0;
unsigned long graphSinceEpoch = 0;  // GET:<epoch> — stream only newer rows
String graphPendingLine = "";
// The phone keeps the long-term archive; the on-device file is a rolling
// buffer, wiped when it gets big so LittleFS never fills up.
const size_t HISTORY_MAX_BYTES = 300 * 1024;

// ---- PIN DEFINITIONS (ESP32-S3) ----
const int LEFT_AIR_IN_PIN  = 2;
const int LEFT_AIR_OUT_PIN = 42;
const int RIGHT_AIR_IN_PIN = 41;
const int RIGHT_AIR_OUT_PIN = 40;
const int TANK_DUMP_PIN = 39;
const int LEFT_SENSOR_PIN = 4;
const int RIGHT_SENSOR_PIN = 5;
const int TANK_SENSOR_PIN = 6;

// Relay logic - Active-HIGH: 3.3V triggers optocoupler to GND, 0V = relay off
// Active-HIGH is required for 3.3V GPIO → 5V relay boards to avoid chatter
#define RELAY_ON HIGH
#define RELAY_OFF LOW

// Service and Characteristics
#define SERVICE_UUID           "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define CHAR_LEFT_PSI_UUID     "beb5483e-36e1-4688-b7f5-ea07361b26a8"
#define CHAR_RIGHT_PSI_UUID    "beb5483e-36e2-4688-b7f5-ea07361b26a8"
#define CHAR_TANK_PSI_UUID     "beb5483e-36e4-4688-b7f5-ea07361b26a8"
#define CHAR_CMD_UUID          "beb5483e-36e3-4688-b7f5-ea07361b26a8"
#define CHAR_GRAPH_UUID        "beb5483e-36e5-4688-b7f5-ea07361b26a8"
#define CHAR_OTA_STATUS_UUID   "beb5483e-36e6-4688-b7f5-ea07361b26a8"
#define CHAR_VERSION_UUID      "beb5483e-36e7-4688-b7f5-ea07361b26a8"
#define CHAR_FW_DATA_UUID      "beb5483e-36e8-4688-b7f5-ea07361b26a8"
#define CHAR_MODE_UUID         "beb5483e-36e9-4688-b7f5-ea07361b26a8"
#define CHAR_SECURITY_UUID     "beb5483e-36ea-4688-b7f5-ea07361b26a8"

// ---- SECURITY (fw 2.5.0) ----
// Pairing: the controller "displays" a 6-digit passkey (it has no screen, so
// the passkey is the PIN saved in NVS) and the phone / dash screen types it.
// Every writable characteristic needs an encrypted link authenticated with
// that PIN (the stack refuses the write otherwise, which is also what makes
// Android pop its pairing dialog). New pairings are accepted only while a
// pairing window is open; the rest of the time the passkey is a random number
// nobody knows, so knowing the PIN alone is not enough to add a device.
//   - No PIN saved yet (first boot of 2.5.0, or after RESETSEC): SETUP. For
//     10 min after boot the security characteristic takes SETPIN:<6 digits>
//     from anyone, once; that opens a 10-min pairing window.
//   - PAIR:OPEN from an already-paired device opens a 3-min window.
//   - RESETSEC typed on the USB serial console forgets the PIN and every bond
//     (physical access = the recovery path).
//   - fw 2.5.1: SETPIN:<6 digits> typed on the USB serial console sets (or
//     replaces) the PIN and opens a 10-min pairing window, at any time. Same
//     trust as RESETSEC: whoever holds the cable owns the board anyway.
// The PIN lives only in this controller's NVS and in the house repo's
// gitignored ESPHome secrets — never in this public repo or its binaries.
uint32_t pairPin = 0;                 // 0 = not set (SETUP)
unsigned long pairWindowUntil = 0;    // millis(); pairing allowed while in the future
bool pairWindowWasOpen = false;
const unsigned long SETUP_WINDOW_MS = 10UL * 60UL * 1000UL;
const unsigned long PAIR_WINDOW_MS = 3UL * 60UL * 1000UL;
const unsigned long SETUP_PAIR_WINDOW_MS = 10UL * 60UL * 1000UL;
volatile bool pairAttempted = false;  // a NEW pairing reached the passkey step
volatile int pairLogPending = 0;      // 1 = paired, 2 = pairing failed (logged in loop)
String securityStatusValue = "";
unsigned long lastSecurityPublishMs = 0;

// Public half of the firmware signing key. The private half is a GitHub
// Actions secret (FW_SIGNING_KEY) that CI signs every build with.
static const char FW_SIGN_PUBKEY_PEM[] =
  "-----BEGIN PUBLIC KEY-----\n"
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEfd7pad8U5mBEIMINuXxbtDZ9EGhg\n"
  "6EyivyC/REj1F1yUaCUA4MLGaWDupyw5jyT46r54ZS4zEvI6Z1qUk4rq7Q==\n"
  "-----END PUBLIC KEY-----\n";
uint8_t fwSig[80];                    // DER ECDSA signature from FWSIG:
size_t fwSigLen = 0;
mbedtls_sha256_context fwSha;

// ---- VALVE WRAPPER + LIFETIME ACTUATION COUNTERS ----
// All solenoid writes go through setValve so every OFF->ON edge is counted.
// Counters persist in NVS (saved every 10 min when changed, and on STATS).
uint32_t valveCount[5] = {0, 0, 0, 0, 0}; // Lin, Lout, Rin, Rout, Dump
bool valveState[5] = {false, false, false, false, false};
bool valveCountsDirty = false;
unsigned long lastCounterSave = 0;

int valveIndex(int pin) {
  if (pin == LEFT_AIR_IN_PIN) return 0;
  if (pin == LEFT_AIR_OUT_PIN) return 1;
  if (pin == RIGHT_AIR_IN_PIN) return 2;
  if (pin == RIGHT_AIR_OUT_PIN) return 3;
  if (pin == TANK_DUMP_PIN) return 4;
  return -1;
}

void setValve(int pin, bool on) {
  int i = valveIndex(pin);
  if (i >= 0 && on && !valveState[i]) {
    valveCount[i]++;
    valveCountsDirty = true;
  }
  if (i >= 0) valveState[i] = on;
  digitalWrite(pin, on ? RELAY_ON : RELAY_OFF);
}

bool anyValveOpen() {
  for (int i = 0; i < 5; i++) if (valveState[i]) return true;
  return false;
}

void saveValveCounters() {
  if (!valveCountsDirty) return;
  prefs.begin("airsus", false);
  for (int i = 0; i < 5; i++) {
    char key[4] = {'c', (char)('0' + i), 0, 0};
    prefs.putUInt(key, valveCount[i]);
  }
  prefs.end();
  valveCountsDirty = false;
  lastCounterSave = millis();
}

void stopAllSolenoids() {
  setValve(LEFT_AIR_IN_PIN, false);
  setValve(LEFT_AIR_OUT_PIN, false);
  setValve(RIGHT_AIR_IN_PIN, false);
  setValve(RIGHT_AIR_OUT_PIN, false);
  setValve(TANK_DUMP_PIN, false);
}

// ---- EVENT LOG ----
// /events.csv rows: epoch,CODE[:detail...]. Events before the phone has
// synced the clock are buffered with boot-relative time and written with
// corrected epochs once TIME arrives — so reboot reasons are never lost.
const size_t EVENTS_MAX_BYTES = 100 * 1024;
struct PendingEvent { unsigned long ms; char code[48]; };
PendingEvent pendingEvents[20];
int pendingEventCount = 0;

// History rows logged before the clock is known: buffered in a RAM ring
// (up to 24h) with boot-relative time and back-stamped with real epochs at
// the next TIME sync. The clock survives software reboots via the RTC, so
// this ring only matters after a full power cut.
struct PendingRow { uint32_t ms; int16_t l, r, tk, sl, sr; };
const int PENDING_ROWS_MAX = 1440;
PendingRow pendingRows[PENDING_ROWS_MAX];
int pendingRowCount = 0;
int pendingRowHead = 0;

// The history file is capped, and it used to be deleted outright when it
// filled — up to 8.5 days of rows gone in one tick. That is silent data
// loss whenever the phone is behind (seen in the field: the phone's
// archive a week stale while the device file sat 3 KB over the cap, one
// log tick away from taking the whole record with it). Keep the newest
// half instead. Returns false if anything goes wrong, so the caller can
// fall back to the old wipe rather than let the file grow unbounded.
//
// The copy holds the loop for a second or two, and the loop is what closes
// the valves: the caller only starts it with every valve closed, and it gives
// up at once (file untouched, true) if one opens meanwhile. The next log tick
// tries again; a few rows over the cap do no harm.
bool trimHistoryFile() {
  File src = LittleFS.open("/history.csv", FILE_READ);
  if (!src) return false;
  size_t sz = src.size();
  src.seek(sz / 2);
  src.readStringUntil('\n'); // resume on a row boundary, not mid-row
  LittleFS.remove("/history.tmp");
  File dst = LittleFS.open("/history.tmp", FILE_WRITE);
  if (!dst) {
    src.close();
    return false;
  }
  uint8_t buf[512];
  bool ok = true;
  while (src.available()) {
    if (anyValveOpen()) {
      dst.close();
      src.close();
      LittleFS.remove("/history.tmp");
      return true;
    }
    int n = src.read(buf, sizeof(buf));
    if (n <= 0) break;
    if (dst.write(buf, n) != (size_t)n) {
      ok = false;
      break;
    }
  }
  dst.close();
  src.close();
  if (!ok) {
    LittleFS.remove("/history.tmp");
    return false;
  }
  LittleFS.remove("/history.csv");
  return LittleFS.rename("/history.tmp", "/history.csv");
}

void flushPendingRows() {
  if (pendingRowCount == 0 || !timeSet) return;
  File f = LittleFS.open("/history.csv", FILE_APPEND);
  if (f) {
    int start = (pendingRowHead - pendingRowCount + PENDING_ROWS_MAX) % PENDING_ROWS_MAX;
    for (int i = 0; i < pendingRowCount; i++) {
      PendingRow &p = pendingRows[(start + i) % PENDING_ROWS_MAX];
      f.printf("%lu,%d,%d,%d,%d,%d\n", bootTimestamp + p.ms / 1000, p.l, p.r, p.tk, p.sl, p.sr);
    }
    f.close();
  }
  pendingRowCount = 0;
}

void writeEventRow(unsigned long epoch, const char* code) {
  File check = LittleFS.open("/events.csv", FILE_READ);
  if (check) {
    size_t sz = check.size();
    check.close();
    if (sz > EVENTS_MAX_BYTES) LittleFS.remove("/events.csv");
  }
  File f = LittleFS.open("/events.csv", FILE_APPEND);
  if (f) {
    f.printf("%lu,%s\n", epoch, code);
    f.close();
  }
}

void logEvent(const String& code) {
  Serial.println("EVENT: " + code);
  if (!timeSet) {
    if (pendingEventCount < 20) {
      pendingEvents[pendingEventCount].ms = millis();
      strncpy(pendingEvents[pendingEventCount].code, code.c_str(), 47);
      pendingEvents[pendingEventCount].code[47] = 0;
      pendingEventCount++;
    }
    return;
  }
  writeEventRow(bootTimestamp + millis() / 1000, code.c_str());
}

void flushPendingEvents() {
  for (int i = 0; i < pendingEventCount; i++) {
    writeEventRow(bootTimestamp + pendingEvents[i].ms / 1000, pendingEvents[i].code);
  }
  pendingEventCount = 0;
}

void startDrain() {
  commandReceived = false;
  leftState = IDLE;
  rightState = IDLE;
  stopAllSolenoids();
  resetDailyState();
  drainPhase = DRAIN_BAGS;
  drainStartMs = drainPhaseMs = millis();
  setValve(LEFT_AIR_OUT_PIN, true);
  delay(300); // stagger so solenoid inrush never stacks
  setValve(RIGHT_AIR_OUT_PIN, true);
  logEvent("DRAINSTART");
  setOtaStatus("DRAIN:BAGS", false);
}

void endDrain(const char* reason) {
  stopAllSolenoids();
  drainPhase = DRAIN_OFF;
  logEvent("DRAINEND:" + String((millis() - drainStartMs) / 1000) + "s:" + reason);
  setOtaStatus(String("Drain ") + reason + ".", false);
}

// Open one side's in+out pair so tank air bleeds through that bag circuit
void drainOpenSide(bool right) {
  setValve(right ? RIGHT_AIR_OUT_PIN : LEFT_AIR_OUT_PIN, true);
  delay(300); // stagger inrush
  setValve(right ? RIGHT_AIR_IN_PIN : LEFT_AIR_IN_PIN, true);
}

void drainCloseSide(bool right) {
  setValve(right ? RIGHT_AIR_IN_PIN : LEFT_AIR_IN_PIN, false);
  setValve(right ? RIGHT_AIR_OUT_PIN : LEFT_AIR_OUT_PIN, false);
}

const char* resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_SW: return "restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_EXT: return "ext-reset";
    default: return "other";
  }
}

// Persist an OTA status message so it survives the reboot after an
// update attempt; the app reads and clears it on next connect.
// fw 2.5.1: true once pService->start() has run. notify() before that
// dereferences a service pointer that is not set yet and crashes the board
// (fw 2.5.0 crash-looped on every boot: publishSecurityStatus() in setup()).
bool bleServiceStarted = false;

void setOtaStatus(const String& msg, bool persist) {
  pCharOtaStatus->setValue(msg.c_str());
  if (bleServiceStarted) pCharOtaStatus->notify();
  if (persist) {
    prefs.begin("airsus", false);
    prefs.putString("otamsg", msg);
    prefs.end();
  }
  Serial.println("OTA status: " + msg);
}

void loadWifiCredentials() {
  prefs.begin("airsus", true);
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  driveMode = prefs.getUChar("mode", 0) == 1 ? MODE_DAILY : MODE_TOW;
  dailyTargetPsi = prefs.getInt("dtgt", 10);
  prefs.end();
  if (dailyTargetPsi < DAILY_MIN_PSI) dailyTargetPsi = DAILY_MIN_PSI;
  if (dailyTargetPsi > 50) dailyTargetPsi = 50;
}

void publishModeStatus(const String& s) {
  if (s == modeStatusValue) return;
  modeStatusValue = s;
  pCharMode->setValue(s.c_str());
  if (bleServiceStarted) pCharMode->notify();
  Serial.println("Mode status: " + s);
}

void clearLeakGuard() {
  dailyFillFails[0] = dailyFillFails[1] = 0;
  dailyFillStopped[0] = dailyFillStopped[1] = false;
}

void resetDailyState() {
  dailyFillingL = dailyFillingR = false;
  dailyDeflatingL = dailyDeflatingR = false;
  dailyCooldownL = dailyCooldownR = 0;
  dailyHighSinceL = dailyLowSinceL = 0;
  dailyHighSinceR = dailyLowSinceR = 0;
  dailySettleUntil = 0;
  clearLeakGuard();
}

void setDriveMode(DriveMode m) {
  driveMode = m;
  prefs.begin("airsus", false);
  prefs.putUChar("mode", m == MODE_DAILY ? 1 : 0);
  prefs.end();
  stopAllSolenoids();
  commandReceived = false;
  leftState = IDLE;
  rightState = IDLE;
  resetDailyState();
  logEvent(m == MODE_DAILY ? "MODE:DAILY" : "MODE:TOW");
  modeStatusValue = ""; // force republish
  if (m == MODE_TOW) {
    publishModeStatus("T");
  } else {
    // loop() takes over within a second; publish a provisional state now
    publishModeStatus("D:OK:" + String(dailyTargetPsi));
  }
  Serial.println(m == MODE_DAILY ? "Mode: DAILY" : "Mode: TOW");
}

// One side of DAILY-mode maintenance. Fill/deflate toward dailyTargetPsi
// with hysteresis; fill attempts are time-capped so a burst bag or empty
// tank can't hold a valve open indefinitely.
void serviceDailySide(int psi, int inPin, int outPin,
                      bool &filling, bool &deflating,
                      unsigned long &fillStart, unsigned long &cooldownUntil,
                      bool tankOk, bool &wantsButCant,
                      int &fillFrom, int &deflFrom,
                      unsigned long &highSince, unsigned long &lowSince, char side) {
  if (psi < 0) { // no sensor reading — keep this side's valves shut
    filling = false;
    deflating = false;
    setValve(inPin, false);
    setValve(outPin, false);
    return;
  }

  const int si = (side == 'L') ? 0 : 1;
  if (dailyFillStopped[si] && psi >= dailyStopPsi[si] + DAILY_LEAK_RESUME_PSI) {
    dailyFillStopped[si] = false;        // pressure came back: aired up by hand
    dailyFillFails[si] = 0;
    logEvent(String("DLEAKCLR") + side + ":" + String(psi));
  }

  if (deflating) {
    if (psi <= dailyTargetPsi) {
      deflating = false;
      setValve(outPin, false);
      dailySettleUntil = millis() + DAILY_SETTLE_MS;
      logEvent(String("DDEFL") + side + ":" + String(deflFrom) + ">" + String(psi));
    }
    return;
  }

  if (filling) {
    if (psi >= dailyTargetPsi) {
      filling = false;
      setValve(inPin, false);
      dailySettleUntil = millis() + DAILY_SETTLE_MS;
      dailyFillFails[si] = 0;
      logEvent(String("DFILL") + side + ":" + String((millis() - fillStart) / 1000) + "s:" + String(fillFrom) + ">" + String(psi));
    } else if (millis() - fillStart > DAILY_FILL_MAX_MS) {
      filling = false;
      setValve(inPin, false);
      cooldownUntil = millis() + DAILY_COOLDOWN_MS;
      dailySettleUntil = millis() + DAILY_SETTLE_MS;
      logEvent(String("DFILLCAP") + side + ":" + String(fillFrom) + ">" + String(psi));
      Serial.println("Daily fill attempt capped; cooling down.");
      if (psi - fillFrom >= DAILY_FILL_MIN_GAIN) {
        dailyFillFails[si] = 0;          // slow, but it is filling
      } else if (++dailyFillFails[si] >= DAILY_FILL_MAX_FAILS) {
        dailyFillStopped[si] = true;
        dailyStopPsi[si] = psi;
        logEvent(String("DLEAK") + side + ":" + String(psi));
        Serial.println("Daily fill stopped on this side: 3 attempts gained nothing (leak?).");
      }
    } else if (!tankOk) {
      filling = false;
      setValve(inPin, false);
      dailySettleUntil = millis() + DAILY_SETTLE_MS;
      wantsButCant = true;
    }
    return;
  }

  // Entry gating: track how long the pressure has been continuously out of
  // band. A road-bump transient resets within a second and never acts; a
  // real leak or overfill persists past DAILY_SUSTAIN_MS and does.
  bool high = psi >= dailyTargetPsi + DAILY_DEFL_HYST;
  bool low = psi <= dailyTargetPsi - DAILY_FILL_HYST || psi < DAILY_MIN_PSI;
  if (!high) highSince = 0;
  else if (highSince == 0) highSince = millis();
  if (!low) lowSince = 0;
  else if (lowSince == 0) lowSince = millis();

  if (millis() < dailySettleUntil) return; // lines still settling after a close

  if (high && millis() - highSince >= DAILY_SUSTAIN_MS) {
    deflating = true;
    deflFrom = psi;
    setValve(inPin, false);
    setValve(outPin, true);
  } else if (low && millis() - lowSince >= DAILY_SUSTAIN_MS) {
    if (!tankOk) {
      wantsButCant = true;
    } else if (dailyFillStopped[si]) {
      // leak guard: this side doesn't fill until the pressure comes back
    } else if (millis() >= cooldownUntil) {
      filling = true;
      fillStart = millis();
      fillFrom = psi;
      setValve(outPin, false);
      setValve(inPin, true);
    }
  }
}

void serviceDailyMode() {
  // Unknown tank sensor: allow fills (the 30s cap is the backstop)
  bool tankOk = (tankPsi < 0) ? true : (tankPsi >= dailyTargetPsi + TANK_FILL_MARGIN);
  bool wantsButCant = false;

  serviceDailySide(leftPsi, LEFT_AIR_IN_PIN, LEFT_AIR_OUT_PIN,
                   dailyFillingL, dailyDeflatingL, dailyFillStartL, dailyCooldownL,
                   tankOk, wantsButCant, dailyFillFromL, dailyDeflFromL,
                   dailyHighSinceL, dailyLowSinceL, 'L');
  serviceDailySide(rightPsi, RIGHT_AIR_IN_PIN, RIGHT_AIR_OUT_PIN,
                   dailyFillingR, dailyDeflatingR, dailyFillStartR, dailyCooldownR,
                   tankOk, wantsButCant, dailyFillFromR, dailyDeflFromR,
                   dailyHighSinceR, dailyLowSinceR, 'R');

  bool bagsCritical = ((leftPsi >= 0 && leftPsi < DAILY_MIN_PSI) ||
                       (rightPsi >= 0 && rightPsi < DAILY_MIN_PSI)) && !tankOk;
  String st;
  if (dailyFillStopped[0] || dailyFillStopped[1]) { st = "LEAK"; dailyStatusCode = 5; }
  else if (bagsCritical) { st = "LOWBAGS"; dailyStatusCode = 4; }
  else if (wantsButCant) { st = "LOWTANK"; dailyStatusCode = 3; }
  else if (dailyFillingL || dailyFillingR) { st = "FILL"; dailyStatusCode = 1; }
  else if (dailyDeflatingL || dailyDeflatingR) { st = "DEFL"; dailyStatusCode = 2; }
  else { st = "OK"; dailyStatusCode = 0; }

  // Log warning transitions to the event log
  const bool warn = (st == "LOWTANK" || st == "LOWBAGS" || st == "LEAK");
  if (warn && st != lastDailyWarn) {
    logEvent("WARN:" + st);
  }
  lastDailyWarn = warn ? st : "";

  publishModeStatus("D:" + st + ":" + String(dailyTargetPsi));
}

void abortFwTransfer(const String& reason) {
  fwSigLen = 0;
  if (fwReceiving) {
    fwReceiving = false;
    Update.abort();
  }
  setOtaStatus("FWERR:" + reason, false);
}

// ---- SECURITY helpers (fw 2.5.0, see the SECURITY section at the top) ----
bool pairingOpen() {
  return pairPin != 0 && (long)(pairWindowUntil - millis()) > 0;
}

uint32_t randomPasskey() {
  uint32_t k;
  do { k = 100000 + (esp_random() % 900000); } while (k == pairPin || k == 123456);
  return k;
}

// The passkey NimBLE hands out at the next pairing: the PIN while a pairing
// window is open, otherwise a fresh random number nobody can know.
void applyPasskey() {
  BLESecurity::setPassKey(true, pairingOpen() ? pairPin : randomPasskey());
}

int bondCount() {
  ble_addr_t peers[8];
  int n = 0;
  if (ble_store_util_bonded_peers(peers, &n, 8) != 0) return -1;
  return n;
}

// Called from loop() only (window changes are noticed there), so the String
// is never written by two tasks. Readable by anyone (no secret in it): SETUP (no PIN yet, SETPIN accepted),
// SETUP:CLOSED (no PIN, the 10-min window after boot is over), PAIRING:<bonds>
// or LOCKED:<bonds>.
void publishSecurityStatus() {
  String st;
  if (pairPin == 0) st = millis() < SETUP_WINDOW_MS ? "SETUP" : "SETUP:CLOSED";
  else st = String(pairingOpen() ? "PAIRING:" : "LOCKED:") + String(bondCount());
  lastSecurityPublishMs = millis();
  if (st == securityStatusValue) return;
  securityStatusValue = st;
  if (pCharSecurity) {
    pCharSecurity->setValue(st.c_str());
    if (bleServiceStarted) pCharSecurity->notify();
  }
  Serial.println("Security: " + st);
}

bool parsePin(const String& v, uint32_t& out) {
  if (v.length() != 6) return false;
  for (unsigned i = 0; i < 6; i++) if (!isDigit(v[i])) return false;
  out = (uint32_t)v.toInt();
  return out >= 100000; // six digits, no leading zero (it gets lost in YAML secrets)
}

void savePin(uint32_t pin) {
  pairPin = pin;
  prefs.begin("airsus", false);
  prefs.putUInt("pin", pin);
  prefs.end();
}

// ECDSA P-256 over SHA-256 of the whole image, against the compiled-in key.
bool signatureValid(const uint8_t digest[32]) {
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  bool ok = mbedtls_pk_parse_public_key(&pk, (const unsigned char *)FW_SIGN_PUBKEY_PEM,
                                        sizeof(FW_SIGN_PUBKEY_PEM)) == 0 &&
            mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, fwSig, fwSigLen) == 0;
  mbedtls_pk_free(&pk);
  return ok;
}

// Writes are refused by the stack unless the link is encrypted with the PIN
// (PROPERTY_WRITE_ENC | _AUTHEN); this re-checks it in the callback anyway.
bool linkTrusted(ble_gap_conn_desc* desc) {
  return desc != nullptr && desc->sec_state.encrypted && desc->sec_state.authenticated;
}

class MySecurityCallbacks : public BLESecurityCallbacks {
  uint32_t onPassKeyRequest() override { return 0; }      // we display, never type
  void onPassKeyNotify(uint32_t) override { pairAttempted = true; }  // a NEW pairing (not a reconnect)
  bool onSecurityRequest() override { return true; }
  bool onConfirmPIN(uint32_t) override { return false; }  // numeric comparison: never (display-only)
  void onAuthenticationComplete(ble_gap_conn_desc *desc) override {
    if (!pairAttempted) return;                            // an existing bond re-encrypting
    pairAttempted = false;
    pairLogPending = (desc != nullptr && desc->sec_state.encrypted && desc->sec_state.authenticated) ? 1 : 2;
  }
};

// SETUP only: SETPIN:<6 digits>, once, in the first 10 min after boot.
class MySecurityCharCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *pCharacteristic, ble_gap_conn_desc *desc) override {
    String v = pCharacteristic->getValue();
    pCharacteristic->setValue(securityStatusValue.c_str()); // never leave the written PIN readable
    if (!v.startsWith("SETPIN:")) return;
    if (pairPin != 0) {
      setOtaStatus("A pairing PIN is already set.", false);
      return;
    }
    if (millis() >= SETUP_WINDOW_MS) {
      setOtaStatus("Setup window closed. Power the controller off and on, then set the PIN within 10 minutes.", false);
      return;
    }
    uint32_t pin;
    if (!parsePin(v.substring(7), pin)) {
      setOtaStatus("The PIN must be 6 digits and not start with 0.", false);
      return;
    }
    savePin(pin);
    pairWindowUntil = millis() + SETUP_PAIR_WINDOW_MS;
    applyPasskey();
    logEvent("PINSET");
    setOtaStatus("Pairing PIN saved. Enter it when your phone asks to pair.", false);
    if (desc != nullptr) ble_gap_security_initiate(desc->conn_handle); // pair this phone now
  }
};

class MyServerCallbacks: public BLEServerCallbacks {
    void onConnect(BLEServer* pServer) {
      connCount++;
      deviceConnected = true;
      // Advertising stops when a client connects; keep it going so a second
      // client can still find us (and the status broadcast keeps flowing).
      if (connCount < MAX_CONN) BLEDevice::startAdvertising();
    };
    void onConnect(BLEServer* pServer, ble_gap_conn_desc* desc) {
      pairAttempted = false;
      applyPasskey();  // a fresh random passkey per connection while locked
      // Ask for encryption at once: a paired device re-encrypts with its stored
      // key; a new one gets the phone's pairing dialog (useful only while a
      // pairing window is open). In SETUP the PIN comes first (SETPIN).
      if (pairPin != 0 && desc != nullptr) ble_gap_security_initiate(desc->conn_handle);
    }
    void onDisconnect(BLEServer* pServer) {
      if (connCount > 0) connCount--;
      deviceConnected = connCount > 0;
      if (drainPhase != DRAIN_OFF) {
        // A deliberate, time-capped air-down keeps running through a
        // dropped connection — don't release its valves here.
        if (fwReceiving && connCount == 0) {
          fwReceiving = false;
          Update.abort();
        }
        return;
      }
      setValve(TANK_DUMP_PIN, false); // never leave the dump latched
      if (driveMode == MODE_TOW) {
        // Safety stop on disconnect — manual control needs a live phone.
        // Unchanged with two clients: EITHER one dropping stops a TOW
        // adjustment in progress (fail safe; re-send SET to resume).
        // DAILY maintenance is autonomous and keeps running.
        commandReceived = false;
        stopAllSolenoids();
        targetLeftPsi = 0;
        targetRightPsi = 0;
        leftState = IDLE;
        rightState = IDLE;
      }
      // A firmware transfer belongs to one client. Abort at once only when
      // nobody is left; if another client stays connected (the dash screen),
      // the 30s stall watchdog in loop() aborts a transfer whose sender left —
      // so the screen dropping off can never kill the phone's update.
      if (fwReceiving && connCount == 0) {
        fwReceiving = false;
        Update.abort();
        Serial.println("FW transfer aborted: BLE disconnected");
      }
    }
};

class MyCmdCallbacks: public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic *pCharacteristic, ble_gap_conn_desc *desc) override {
      if (!linkTrusted(desc)) return; // fw 2.5.0: paired devices only
      String rxValue = pCharacteristic->getValue(); // Now officially String for > 3.0.0

      // Expected format: SET:80:85  (Left:Right); "-" leaves that side
      // untouched (per-side set), e.g. SET:80:- or SET:-:85
      if (rxValue.startsWith("SET:")) {
        if (drainPhase != DRAIN_OFF) {
          setOtaStatus("Air-down in progress — stop it first.", false);
          return;
        }
        if (driveMode == MODE_DAILY) {
          setOtaStatus("In Daily mode — switch to Tow for manual control.", false);
          return;
        }
        int firstColon = rxValue.indexOf(':');
        int secondColon = rxValue.indexOf(':', firstColon + 1);

        if (firstColon != -1 && secondColon != -1) {
          String leftStr = rxValue.substring(firstColon + 1, secondColon);
          String rightStr = rxValue.substring(secondColon + 1);

          commandReceived = true; // NOW activate the control loop

          if (leftStr != "-") {
            targetLeftPsi = leftStr.toInt();
            if (leftPsi >= 0) {
              if (targetLeftPsi > leftPsi) leftState = FILLING;
              else if (targetLeftPsi < leftPsi) leftState = DEFLATING;
              else leftState = IDLE;
            } else {
              leftState = IDLE;
            }
          }

          if (rightStr != "-") {
            targetRightPsi = rightStr.toInt();
            if (rightPsi >= 0) {
              if (targetRightPsi > rightPsi) rightState = FILLING;
              else if (targetRightPsi < rightPsi) rightState = DEFLATING;
              else rightState = IDLE;
            } else {
              rightState = IDLE;
            }
          }

          Serial.print("New targets - Left: ");
          Serial.print(targetLeftPsi);
          Serial.print(" Right: ");
          Serial.println(targetRightPsi);
        }
      } else if (rxValue == "MODE:TOW") {
        setDriveMode(MODE_TOW);
      } else if (rxValue == "MODE:DAILY") {
        setDriveMode(MODE_DAILY);
      } else if (rxValue.startsWith("DTGT:")) {
        int t = rxValue.substring(5).toInt();
        if (t < DAILY_MIN_PSI) t = DAILY_MIN_PSI;
        if (t > 50) t = 50;
        dailyTargetPsi = t;
        clearLeakGuard();                // a new target = try again
        prefs.begin("airsus", false);
        prefs.putInt("dtgt", t);
        prefs.end();
        modeStatusValue = ""; // force republish with the new target
        if (driveMode == MODE_DAILY) serviceDailyMode();
        else publishModeStatus("T");
        Serial.print("Daily target set to ");
        Serial.println(t);
      } else if (rxValue == "DUMP:1") {
        dumpStartMs = millis();
        setValve(TANK_DUMP_PIN, true);
        Serial.println("Dumping tank...");
      } else if (rxValue == "DUMP:0") {
        setValve(TANK_DUMP_PIN, false);
        if (dumpStartMs > 0) {
          logEvent("DUMP:" + String((millis() - dumpStartMs) / 1000));
          dumpStartMs = 0;
        }
        Serial.println("Stopped dumping tank.");
      } else if (rxValue == "DRAIN:1") {
        if (drainPhase == DRAIN_OFF) startDrain();
      } else if (rxValue == "DRAIN:0") {
        if (drainPhase != DRAIN_OFF) endDrain("stopped");
      } else if (rxValue == "STATS") {
        saveValveCounters();
        String s = "STATS:Lin=" + String(valveCount[0]) + ",Lout=" + String(valveCount[1]) +
                   ",Rin=" + String(valveCount[2]) + ",Rout=" + String(valveCount[3]) +
                   ",Dump=" + String(valveCount[4]);
        setOtaStatus(s, false);
      } else if (rxValue == "INFO") {
        // Device internals for the diagnostics report: uptime, clock state,
        // buffered rows/events, history file row count + time span (proves
        // whether graph gaps are missing on-device or lost in sync), write
        // errors, free heap
        size_t histSz = 0, evSz = 0;
        unsigned long hFirst = 0, hLast = 0;
        unsigned int hRows = 0;
        File f1 = LittleFS.open("/history.csv", FILE_READ);
        if (f1) {
          histSz = f1.size();
          String first = f1.readStringUntil('\n');
          hFirst = strtoul(first.c_str(), NULL, 10);
          if (first.length() > 0) hRows = 1;
          uint8_t buf[256];
          int n;
          while ((n = f1.read(buf, sizeof(buf))) > 0) {
            for (int i = 0; i < n; i++) if (buf[i] == '\n') hRows++;
          }
          if (histSz > 80) {
            f1.seek(histSz - 80);
            f1.readStringUntil('\n'); // discard the partial line
            while (f1.available()) {
              String l = f1.readStringUntil('\n');
              unsigned long e = strtoul(l.c_str(), NULL, 10);
              if (e > 0) hLast = e;
            }
          } else {
            hLast = hFirst;
          }
          f1.close();
        }
        File f2 = LittleFS.open("/events.csv", FILE_READ);
        if (f2) { evSz = f2.size(); f2.close(); }
        char buf[220];
        snprintf(buf, sizeof(buf), "INFO:up=%lus,clock=%d,pendRows=%d,pendEv=%d,hist=%uB/%ur/%lu-%lu,histErr=%u,ev=%uB,heap=%u",
                 millis() / 1000, timeSet ? 1 : 0, pendingRowCount, pendingEventCount,
                 (unsigned)histSz, hRows, hFirst, hLast, histWriteErrors,
                 (unsigned)evSz, (unsigned)ESP.getFreeHeap());
        setOtaStatus(String(buf), false);
      } else if (rxValue == "PAIR:OPEN") {
        // From a paired device: let ONE more phone (or a replaced screen) pair.
        pairWindowUntil = millis() + PAIR_WINDOW_MS;
        applyPasskey();
        logEvent("PAIROPEN");
        setOtaStatus("Pairing open for 3 minutes. Connect the new device and enter the PIN.", false);
      } else if (rxValue == "PAIR:CLOSE") {
        pairWindowUntil = millis();
        applyPasskey();
        setOtaStatus("Pairing closed.", false);
      } else if (rxValue.startsWith("SETPIN:")) {
        // Change the PIN. Devices already paired keep working (they use their
        // stored key, not the PIN); the dash screen's secrets need the new one
        // only for its next fresh pairing.
        uint32_t pin;
        if (!parsePin(rxValue.substring(7), pin)) {
          setOtaStatus("The PIN must be 6 digits and not start with 0.", false);
          return;
        }
        savePin(pin);
        applyPasskey();
        logEvent("PINSET");
        setOtaStatus("Pairing PIN changed.", false);
      } else if (rxValue.startsWith("FWSIG:")) {
        // DER ECDSA signature of the image, hex; must come before FWBEGIN.
        String hex = rxValue.substring(6);
        hex.trim();
        fwSigLen = 0;
        if (hex.length() < 16 || hex.length() % 2 != 0 || hex.length() / 2 > sizeof(fwSig)) {
          setOtaStatus("FWERR:bad signature format", false);
          return;
        }
        for (unsigned i = 0; i < hex.length(); i += 2) {
          char b[3] = { hex[i], hex[i + 1], 0 };
          char *end;
          long v = strtol(b, &end, 16);
          if (*end != 0) { fwSigLen = 0; setOtaStatus("FWERR:bad signature format", false); return; }
          fwSig[fwSigLen++] = (uint8_t)v;
        }
      } else if (rxValue.startsWith("WIFI:")) {
        // Format: WIFI:<ssid>\n<password>  (newline separator — not valid in either field)
        String payload = rxValue.substring(5);
        int sep = payload.indexOf('\n');
        if (sep > 0) {
          wifiSsid = payload.substring(0, sep);
          wifiPass = payload.substring(sep + 1);
          prefs.begin("airsus", false);
          prefs.putString("ssid", wifiSsid);
          prefs.putString("pass", wifiPass);
          prefs.end();
          setOtaStatus("Wi-Fi saved: " + wifiSsid, false);
        } else {
          setOtaStatus("Invalid Wi-Fi setup format.", false);
        }
      } else if (rxValue.startsWith("FWBEGIN:")) {
        // Format: FWBEGIN:<size>:<md5hex>
        int c1 = rxValue.indexOf(':');
        int c2 = rxValue.indexOf(':', c1 + 1);
        if (c2 == -1) {
          setOtaStatus("FWERR:bad begin format", false);
          return;
        }
        size_t size = (size_t) rxValue.substring(c1 + 1, c2).toInt();
        String md5 = rxValue.substring(c2 + 1);
        if (size == 0 || md5.length() != 32) {
          setOtaStatus("FWERR:bad size or md5", false);
          return;
        }
        if (fwSigLen == 0) {
          // fw 2.5.0: only images signed by the repo's build key install.
          setOtaStatus("FWERR:unsigned firmware refused (update the app, then retry)", false);
          return;
        }
        commandReceived = false;
        drainPhase = DRAIN_OFF; // valves shut just below
        stopAllSolenoids();
        leftState = IDLE;
        rightState = IDLE;
        resetDailyState();
        if (!Update.begin(size)) {
          setOtaStatus(String("FWERR:begin failed: ") + Update.errorString(), false);
          return;
        }
        Update.setMD5(md5.c_str());
        mbedtls_sha256_init(&fwSha);
        mbedtls_sha256_starts(&fwSha, 0);
        fwExpectedSize = size;
        fwReceived = 0;
        fwChunkCount = 0;
        fwLastChunkTime = millis();
        fwReceiving = true;
        Serial.printf("FW transfer started: %u bytes, md5 %s\n", (unsigned)size, md5.c_str());
        setOtaStatus("FWREADY", false);
      } else if (rxValue == "FWEND") {
        if (!fwReceiving) {
          setOtaStatus("FWERR:no transfer in progress", false);
          return;
        }
        fwReceiving = false;
        if (fwReceived != fwExpectedSize) {
          Update.abort();
          setOtaStatus("FWERR:size mismatch, got " + String(fwReceived) + " of " + String(fwExpectedSize), false);
          return;
        }
        uint8_t digest[32];
        mbedtls_sha256_finish(&fwSha, digest);
        mbedtls_sha256_free(&fwSha);
        if (!signatureValid(digest)) {
          Update.abort();
          fwSigLen = 0;
          logEvent("FWBADSIG");
          setOtaStatus("FWERR:signature check failed - not an official build", false);
          return;
        }
        fwSigLen = 0;
        if (!Update.end(true)) { // verifies MD5
          setOtaStatus(String("Update failed: ") + Update.errorString(), true);
          return;
        }
        Serial.println("Update flashed OK. Rebooting...");
        setOtaStatus("Firmware update installed successfully.", true);
        pCharOtaStatus->setValue("FWOK");
        pCharOtaStatus->notify();
        delay(1200); // let the notify get out
        ESP.restart();
      } else if (rxValue == "FWABORT") {
        abortFwTransfer("aborted by app");
      } else if (rxValue == "OTA:1") {
        // Rescue path: join Wi-Fi and open the Arduino IDE network port
        if (fwReceiving) {
          abortFwTransfer("superseded by rescue mode");
        }
        if (wifiSsid.length() == 0) {
          setOtaStatus("No Wi-Fi credentials saved. Use Wi-Fi Setup in the app first.", false);
          return;
        }
        Serial.println("IDE rescue mode requested. Connecting to Wi-Fi...");
        otaMode = true;
        otaWifiConnected = false;
        otaUpdateStarted = false;
        otaStartTime = millis();
        commandReceived = false;
        drainPhase = DRAIN_OFF;
        stopAllSolenoids();

        // Connect to WiFi
        WiFi.mode(WIFI_STA);
        WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
      }
    }
};

class MyFwDataCallbacks: public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic *pCharacteristic, ble_gap_conn_desc *desc) override {
      if (!linkTrusted(desc)) return; // fw 2.5.0: paired devices only
      if (!fwReceiving) return;

      // Raw binary chunk — must use getData/getLength (firmware bytes contain NULs)
      uint8_t* data = pCharacteristic->getData();
      size_t len = pCharacteristic->getLength();
      if (len == 0) return;

      if (Update.write(data, len) != len) {
        abortFwTransfer(String("flash write failed: ") + Update.errorString());
        return;
      }
      mbedtls_sha256_update(&fwSha, data, len);
      fwReceived += len;
      fwChunkCount++;
      fwLastChunkTime = millis();

      // Credit-based flow control: the app waits for this before sending more
      if (fwChunkCount % FW_ACK_EVERY == 0) {
        String ack = "FWACK:" + String(fwReceived);
        pCharOtaStatus->setValue(ack.c_str());
        pCharOtaStatus->notify();
      }
    }
};

class MyOtaStatusCallbacks: public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic *pCharacteristic, ble_gap_conn_desc *desc) override {
      if (!linkTrusted(desc)) return; // fw 2.5.0: paired devices only
      String rxValue = pCharacteristic->getValue();
      if (rxValue == "CLEAR") {
        pCharacteristic->setValue("");
        prefs.begin("airsus", false);
        prefs.remove("otamsg");
        prefs.end();
      }
    }
};

class MyGraphCallbacks: public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic *pCharacteristic, ble_gap_conn_desc *desc) override {
      if (!linkTrusted(desc)) return; // fw 2.5.0: paired devices only
      String rxValue = pCharacteristic->getValue();

      if (rxValue.startsWith("TIME:")) {
         unsigned long currentEpoch = rxValue.substring(5).toInt();
         bootTimestamp = currentEpoch - (millis() / 1000);
         timeSet = true;
         // Mirror into the system clock: the RTC keeps it ticking through
         // software reboots (firmware updates, crashes), so the clock is
         // already synced when we come back up — only a power cut loses it.
         struct timeval tv = { (time_t)currentEpoch, 0 };
         settimeofday(&tv, NULL);
         flushPendingEvents(); // boot/reset events get their real epochs now
         flushPendingRows();   // here (BLE task) — same task as GET, so the
                               // two flush sites can never run concurrently
         Serial.print("Time set! Boot epoch: ");
         Serial.println(bootTimestamp);
      }
      else if (rxValue.startsWith("GET") && !rxValue.startsWith("GETEV")) {
         flushPendingRows(); // make buffered rows part of this sync
         graphSinceEpoch = 0;
         if (rxValue.startsWith("GET:")) {
           graphSinceEpoch = strtoul(rxValue.c_str() + 4, NULL, 10);
         }
         Serial.print("App requested graph data since ");
         Serial.println(graphSinceEpoch);
         graphPendingLine = "";
         isStreamingGraph = true;
         streamingFile = LittleFS.open("/history.csv", FILE_READ);
      }
      else if (rxValue.startsWith("GETEV")) {
         graphSinceEpoch = 0;
         if (rxValue.startsWith("GETEV:")) {
           graphSinceEpoch = strtoul(rxValue.c_str() + 6, NULL, 10);
         }
         graphPendingLine = "";
         isStreamingGraph = true;
         streamingFile = LittleFS.open("/events.csv", FILE_READ);
      }
      else if (rxValue.startsWith("CLEAR")) {
         LittleFS.remove("/history.csv");
         Serial.println("Cleared history");
      }
    }
};

// Push the current readings into the advertisement (see STATUS BROADCAST).
// When something changed (at most every 2 s), plus a refresh every 30 s so a
// BLE host reset can't leave the screen without numbers until the next change.
// Goes through the BLE library's own setters, which call the right stack:
// fw 2.4.0 called the Bluedroid API inside an #if CONFIG_BLUEDROID_ENABLED,
// and the ESP32-S3 Arduino core is built with NimBLE — so the whole broadcast
// compiled away and 2.4.0 never sent it. Once custom advertising data is set,
// the library's start() leaves it alone, so connect/disconnect restarts keep it.
void updateBroadcast() {
  if (broadcastSet && millis() - lastBroadcastMs < 2000) return;
  const bool refresh = !broadcastSet || millis() - lastBroadcastMs >= 30000;
  auto psiByte = [](int p) -> uint8_t { return p < 0 ? 255 : (uint8_t)(p > 254 ? 254 : p); };
  uint8_t flags = 0;
  if (drainPhase != DRAIN_OFF) flags |= 0x01;
  if (driveMode == MODE_TOW && commandReceived && (leftState != IDLE || rightState != IDLE)) flags |= 0x02;
  if (fwReceiving) flags |= 0x04;
  if (connCount > 0) flags |= 0x08;
  const uint8_t daily = driveMode == MODE_DAILY ? 1 : 0;
  const uint8_t status = daily ? dailyStatusCode : 0;
  uint8_t adv[16] = {
    15, 0xFF,                          // AD length, type = manufacturer specific
    0xFF, 0xFF, 'A', 'B', 1,           // company 0xFFFF, magic, layout version
    psiByte(leftPsi), psiByte(rightPsi), psiByte(tankPsi),
    daily, status,
    (uint8_t)dailyTargetPsi, flags,
    psiByte(targetLeftPsi), psiByte(targetRightPsi)
  };
  if (!refresh && memcmp(adv, lastBroadcast, sizeof(adv)) == 0) return;

  // Main advertisement: flags + service UUID (18) + short readings (10) = 31.
  uint8_t shortAd[10] = {
    9, 0xFF, 0xFF, 0xFF, 'a',
    adv[7], adv[8], adv[9],
    (uint8_t)((daily << 7) | ((status & 0x07) << 4) | (flags & 0x0F)),
    (uint8_t)dailyTargetPsi
  };
  BLEAdvertisementData primary;
  primary.setFlags(0x06);                 // LE general discoverable, no BR/EDR
  primary.setCompleteServices(BLEUUID(SERVICE_UUID));
  primary.addData((char *)shortAd, sizeof(shortAd));
  // Scan response: the name (moved here to make room) + the full layout.
  BLEAdvertisementData scanResponse;
  scanResponse.setName("Air Bags");
  scanResponse.addData((char *)adv, sizeof(adv)); // a complete AD structure, raw

  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  // addData() silently drops anything past 31 bytes: only swap in a main
  // advert that kept the service UUID AND the readings.
  const bool mainOk = primary.getPayload().length() == 31 && advertising->setAdvertisementData(primary);
  const bool rspOk = advertising->setScanResponseData(scanResponse);
  if (mainOk && rspOk) {
    memcpy(lastBroadcast, adv, sizeof(adv));
    broadcastSet = true;
    lastBroadcastMs = millis();
  }
}

void setup() {
  Serial.begin(115200);

  // Set pins to OFF state before making them outputs to avoid relay chatter
  setValve(LEFT_AIR_IN_PIN, false);
  setValve(LEFT_AIR_OUT_PIN, false);
  setValve(RIGHT_AIR_IN_PIN, false);
  setValve(RIGHT_AIR_OUT_PIN, false);
  setValve(TANK_DUMP_PIN, false);

  // Initialize Pins
  pinMode(LEFT_AIR_IN_PIN, OUTPUT);
  pinMode(LEFT_AIR_OUT_PIN, OUTPUT);
  pinMode(RIGHT_AIR_IN_PIN, OUTPUT);
  pinMode(RIGHT_AIR_OUT_PIN, OUTPUT);
  pinMode(TANK_DUMP_PIN, OUTPUT);

  stopAllSolenoids();

  if(!LittleFS.begin(true)){
    Serial.println("LittleFS Mount Failed");
  } else {
    Serial.println("LittleFS Mounted Successfully");
  }

  loadWifiCredentials();

  // Lifetime valve actuation counters
  prefs.begin("airsus", true);
  for (int i = 0; i < 5; i++) {
    char key[4] = {'c', (char)('0' + i), 0, 0};
    valveCount[i] = prefs.getUInt(key, 0);
  }
  prefs.end();

  // The RTC keeps time through software resets — if it holds a plausible
  // value, the clock from before the reboot carries straight over and
  // logging never skips a beat. Only a power cut clears it.
  time_t rtcNow = time(NULL);
  if (rtcNow > 1735689600) { // after Jan 1 2025 = RTC survived the reboot
    bootTimestamp = (unsigned long)rtcNow - (millis() / 1000);
    timeSet = true;
    Serial.print("Clock restored from RTC: ");
    Serial.println((unsigned long)rtcNow);
  }

  // Recorded with its true epoch once the clock is known
  logEvent(String("BOOT:") + resetReasonStr() + ":v" FW_VERSION);

  prefs.begin("airsus", true);
  pairPin = prefs.getUInt("pin", 0);
  prefs.end();

  BLEDevice::init("Air Bags");
  // fw 2.5.0 pairing: we "display" the passkey (= the PIN), the phone types
  // it; bonding + MITM + LE Secure Connections. Security is started by hand in
  // onConnect (the library's own auto-start keeps ONE global flag and would
  // skip the second client).
  BLESecurity::setCapability(ESP_IO_CAP_OUT);
  BLESecurity::setAuthenticationMode(true, true, true);
  BLESecurity::setInitEncryptionKey();
  BLESecurity::setRespEncryptionKey();
  BLESecurity::setForceAuthentication(false);
  applyPasskey();
  BLEDevice::setSecurityCallbacks(new MySecurityCallbacks());
  BLEDevice::setMTU(517); // large MTU speeds up BLE firmware transfer
  // fw 2.4.4: full BLE transmit power. The S3's default is +9 dBm and it can do
  // +20; from the truck's dash the screen heard this controller at only -91 to
  // -97 dBm (the controller sits in the under-bed box, behind the cab and the
  // bed). +11 dB on every advert, notification and connection. Controller API
  // via the library, so it is the same call on NimBLE and Bluedroid builds.
  BLEDevice::setPower(ESP_PWR_LVL_P20, ESP_BLE_PWR_TYPE_DEFAULT);
  BLEDevice::setPower(ESP_PWR_LVL_P20, ESP_BLE_PWR_TYPE_ADV);
  BLEDevice::setPower(ESP_PWR_LVL_P20, ESP_BLE_PWR_TYPE_SCAN);

  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new MyServerCallbacks());
  BLEService *pService = pServer->createService(SERVICE_UUID);

  // Left PSI TX
  pCharLeft = pService->createCharacteristic(CHAR_LEFT_PSI_UUID, BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_READ);
  pCharLeft->addDescriptor(new BLE2902());

  // Right PSI TX
  pCharRight = pService->createCharacteristic(CHAR_RIGHT_PSI_UUID, BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_READ);
  pCharRight->addDescriptor(new BLE2902());

  // Tank PSI TX
  pCharTank = pService->createCharacteristic(CHAR_TANK_PSI_UUID, BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_READ);
  pCharTank->addDescriptor(new BLE2902());

  // Command RX
  pCharCmd = pService->createCharacteristic(CHAR_CMD_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR | BLECharacteristic::PROPERTY_WRITE_ENC | BLECharacteristic::PROPERTY_WRITE_AUTHEN);
  pCharCmd->setCallbacks(new MyCmdCallbacks());

  // Graph Data
  pCharGraph = pService->createCharacteristic(CHAR_GRAPH_UUID, BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_ENC | BLECharacteristic::PROPERTY_WRITE_AUTHEN);
  pCharGraph->addDescriptor(new BLE2902());
  pCharGraph->setCallbacks(new MyGraphCallbacks());

  // OTA Status (notify carries FWREADY/FWACK/FWOK/FWERR + human-readable messages)
  pCharOtaStatus = pService->createCharacteristic(CHAR_OTA_STATUS_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_WRITE_ENC | BLECharacteristic::PROPERTY_WRITE_AUTHEN);
  pCharOtaStatus->addDescriptor(new BLE2902());
  pCharOtaStatus->setCallbacks(new MyOtaStatusCallbacks());

  // Surface any status persisted from before the last reboot
  prefs.begin("airsus", true);
  String storedMsg = prefs.getString("otamsg", "");
  prefs.end();
  pCharOtaStatus->setValue(storedMsg.c_str());

  // Firmware Version
  pCharVersion = pService->createCharacteristic(CHAR_VERSION_UUID, BLECharacteristic::PROPERTY_READ);
  pCharVersion->setValue(FW_VERSION);

  // Firmware binary chunks (write-without-response for throughput)
  pCharFwData = pService->createCharacteristic(CHAR_FW_DATA_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR | BLECharacteristic::PROPERTY_WRITE_ENC | BLECharacteristic::PROPERTY_WRITE_AUTHEN);
  pCharFwData->setCallbacks(new MyFwDataCallbacks());

  // Drive mode + DAILY status ("T" or "D:<OK|FILL|DEFL|LOWTANK|LOWBAGS|LEAK>:<target>")
  pCharMode = pService->createCharacteristic(CHAR_MODE_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  pCharMode->addDescriptor(new BLE2902());
  modeStatusValue = (driveMode == MODE_DAILY) ? ("D:OK:" + String(dailyTargetPsi)) : String("T");
  pCharMode->setValue(modeStatusValue.c_str());

  // Pairing state (fw 2.5.0): readable by anyone, and the only characteristic
  // that takes a write from an unpaired device - SETPIN, in SETUP only.
  pCharSecurity = pService->createCharacteristic(CHAR_SECURITY_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_NOTIFY);
  pCharSecurity->addDescriptor(new BLE2902());
  pCharSecurity->setCallbacks(new MySecurityCharCallbacks());
  publishSecurityStatus();  // sets the value only: nothing is notified before start()

  pService->start();
  bleServiceStarted = true;

  BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(SERVICE_UUID);
  pAdvertising->setScanResponse(false);
  pAdvertising->setMinPreferred(0x0);
  BLEDevice::startAdvertising();
  // The status broadcast starts with the first sensor pass in loop(), after
  // the library's async advertising setup has finished.
  Serial.println("Firmware v" FW_VERSION " — waiting for a client connection...");
}

unsigned long lastSensorUpdate = 0;
unsigned long lastControlUpdate = 0;

// fw 2.5.0: pairing-window bookkeeping + the USB-serial recovery command.
String serialLine = "";
void serviceSecurity() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c != '\n') {
      if (serialLine.length() < 32) serialLine += c;
      continue;
    }
    String cmd = serialLine;
    serialLine = "";
    cmd.trim();
    if (cmd == "RESETSEC") {
      // Physical access only: forget the PIN and every paired device. The
      // controller comes back in SETUP (10 min to set a new PIN from the app).
      Serial.println("RESETSEC: forgetting the pairing PIN and all bonds, rebooting...");
      prefs.begin("airsus", false);
      prefs.remove("pin");
      prefs.end();
      ble_store_clear();
      logEvent("RESETSEC");
      delay(300);
      ESP.restart();
    } else if (cmd.startsWith("SETPIN:")) {
      uint32_t pin;
      if (!parsePin(cmd.substring(7), pin)) {
        Serial.println("SETPIN: the PIN must be 6 digits and not start with 0.");
      } else {
        savePin(pin);
        pairWindowUntil = millis() + SETUP_PAIR_WINDOW_MS;
        applyPasskey();
        logEvent("PINSET:usb");
        Serial.println("SETPIN: PIN saved. Pairing is open for 10 minutes.");
      }
    } else if (cmd.length() > 0) {
      Serial.println("Serial commands: SETPIN:<6 digits>, RESETSEC");
    }
  }

  const bool nowOpen = pairingOpen();
  if (nowOpen != pairWindowWasOpen) {
    pairWindowWasOpen = nowOpen;
    applyPasskey();           // window closed -> random passkey again
    publishSecurityStatus();
  }
  if (pairLogPending) {
    logEvent(pairLogPending == 1 ? "PAIRED" : "PAIRFAIL");
    pairLogPending = 0;
    publishSecurityStatus();  // bond count changed
  }
  if (millis() - lastSecurityPublishMs > 5000) publishSecurityStatus(); // SETUP -> SETUP:CLOSED
}

void loop() {
  if (otaMode) {
    if (!otaWifiConnected) {
      if (WiFi.status() == WL_CONNECTED) {
        Serial.println("Wi-Fi Connected! Starting ArduinoOTA rescue port...");
        otaWifiConnected = true;
        otaConnectedTime = millis();

        ArduinoOTA.onStart([]() {
          String type;
          if (ArduinoOTA.getCommand() == U_FLASH) {
            type = "sketch";
          } else { // U_FS
            type = "filesystem";
          }
          Serial.println("Start updating " + type);
          otaUpdateStarted = true;
        });

        ArduinoOTA.onEnd([]() {
          Serial.println("\nEnd");
        });

        ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
          Serial.printf("Progress: %u%%\r", (progress / (total / 100)));
        });

        ArduinoOTA.onError([](ota_error_t error) {
          Serial.printf("Error[%u]: ", error);
        });

        // fw 2.5.0: the rescue port asks for the pairing PIN as its password.
        if (pairPin != 0) ArduinoOTA.setPassword(String(pairPin).c_str());
        ArduinoOTA.begin();
        setOtaStatus("IDE rescue port open on " + WiFi.localIP().toString() + " for 5 minutes.", false);
      } else if (millis() - otaStartTime > 20000) { // 20s timeout
        Serial.println("OTA Wi-Fi Timeout. Rebooting to normal mode.");
        setOtaStatus("Couldn't connect to Wi-Fi \"" + wifiSsid + "\" for rescue mode.", true);
        delay(1000);
        ESP.restart();
      }
    } else {
      ArduinoOTA.handle();

      // 5 min rescue window, then reboot back to normal mode
      if (!otaUpdateStarted && (millis() - otaConnectedTime > 300000)) {
         Serial.println("Rescue window closed. Rebooting to normal mode.");
         setOtaStatus("IDE rescue window closed without an upload.", true);
         delay(200);
         ESP.restart();
      }
    }
    return; // Skip normal air suspension loop while in OTA mode
  }

  // BLE firmware transfer stall watchdog
  if (fwReceiving && millis() - fwLastChunkTime > 30000) {
    abortFwTransfer("transfer stalled (no data for 30s)");
  }

  serviceSecurity();

  // --- 1. SENSOR READING & NOTIFICATION ---
  // Runs whether or not a phone is connected: DAILY maintenance needs
  // live readings on its own. Notifies only reach a connected client.
  // While a daily valve is open, sample and service at 10Hz — at 1Hz a
  // fill from a full tank overshoots the target by several PSI before
  // the valve can close (seen in the field: 8 -> 13-14 with target 10).
  if (!fwReceiving) {
    bool dailyValveActive = dailyFillingL || dailyFillingR || dailyDeflatingL || dailyDeflatingR;
    // Pending-row flushing happens in the BLE task (TIME and GET handlers),
    // never here — a loop-task flush could race the BLE-task one.
    if (millis() - lastSensorUpdate > (dailyValveActive ? 100UL : 500UL)) {
      lastSensorUpdate = millis();

      // LEFT SENSOR on Pin 34 (ADC1)
      int rawAdc = analogRead(LEFT_SENSOR_PIN);
      float voltage = rawAdc * (3.3 / 4095.0);

      // Debug output - check Serial Monitor at 115200 baud
      Serial.print("Raw ADC: ");
      Serial.print(rawAdc);
      Serial.print("  Voltage: ");
      Serial.print(voltage, 3);

      char lStr[10];
      // If voltage is below 0.15V, sensor is probably not connected
      if (voltage < 0.15) {
        sprintf(lStr, "---");
        leftPsi = -1; // flag as disconnected
        Serial.println("  PSI: --- (no sensor)");
      } else {
        // Clamp to valid sensor range
        if (voltage < 0.34) voltage = 0.34;
        if (voltage > 3.09) voltage = 3.09;
        // Map 0.34V-3.09V to 0-150 PSI (10k/22k divider)
        leftPsi = (int)((voltage - 0.34) * (150.0 / (3.09 - 0.34)));
        sprintf(lStr, "%d", leftPsi);
        Serial.print("V  PSI: ");
        Serial.println(leftPsi);
      }
      pCharLeft->setValue((uint8_t*)lStr, strlen(lStr));
      if (deviceConnected) pCharLeft->notify();

      // RIGHT SENSOR on Pin 35 (ADC1)
      int rawAdcR = analogRead(RIGHT_SENSOR_PIN);
      float voltageR = rawAdcR * (3.3 / 4095.0);
      char rStr[10];
      if (voltageR < 0.15) {
        sprintf(rStr, "---");
        rightPsi = -1;
      } else {
        if (voltageR < 0.34) voltageR = 0.34;
        if (voltageR > 3.09) voltageR = 3.09;
        rightPsi = (int)((voltageR - 0.34) * (150.0 / (3.09 - 0.34)));
        sprintf(rStr, "%d", rightPsi);
      }
      pCharRight->setValue((uint8_t*)rStr, strlen(rStr));
      if (deviceConnected) pCharRight->notify();

      // TANK SENSOR on Pin 32 (ADC1)
      int rawAdcT = analogRead(TANK_SENSOR_PIN);
      float voltageT = rawAdcT * (3.3 / 4095.0);
      char tStr[10];
      if (voltageT < 0.15) {
        sprintf(tStr, "---");
        tankPsi = -1;
      } else {
        if (voltageT < 0.34) voltageT = 0.34;
        if (voltageT > 3.09) voltageT = 3.09;
        tankPsi = (int)((voltageT - 0.34) * (150.0 / (3.09 - 0.34)));
        sprintf(tStr, "%d", tankPsi);
      }
      pCharTank->setValue((uint8_t*)tStr, strlen(tStr));
      if (deviceConnected) pCharTank->notify();

      updateBroadcast();
    }

    // --- 2pre. FULL AIR-DOWN SEQUENCE (bags, then tank) ---
    if (drainPhase != DRAIN_OFF && millis() - lastDrainCheck > 1000) {
      lastDrainCheck = millis();
      if (drainPhase == DRAIN_BAGS) {
        bool bagsEmpty = (leftPsi < 0 || leftPsi <= DRAIN_DONE_PSI) &&
                         (rightPsi < 0 || rightPsi <= DRAIN_DONE_PSI);
        if (bagsEmpty || millis() - drainPhaseMs > DRAIN_BAGS_MAX_MS) {
          // No dump valve exists — bleed the tank through one bag circuit
          setValve(LEFT_AIR_OUT_PIN, false);
          setValve(RIGHT_AIR_OUT_PIN, false);
          delay(300);
          drainPhase = DRAIN_TANK;
          drainPhaseMs = millis();
          drainSideRight = false;
          drainSwapMs = millis();
          drainOpenSide(drainSideRight);
          setOtaStatus("DRAIN:TANK", false);
        }
      } else { // DRAIN_TANK: pass-through bleed, alternating sides
        bool tankEmpty = (tankPsi >= 0) && tankPsi <= DRAIN_DONE_PSI;
        if (tankEmpty) {
          endDrain("complete");
        } else if (millis() - drainPhaseMs > DRAIN_TANK_MAX_MS) {
          endDrain("timed out");
        } else if (millis() - drainSwapMs > DRAIN_SWAP_MS) {
          drainCloseSide(drainSideRight);
          delay(300);
          drainSideRight = !drainSideRight;
          drainOpenSide(drainSideRight);
          drainSwapMs = millis();
        }
      }
    }

    // --- 2a. DAILY MODE MAINTENANCE (1s idle, 100ms while valves open) ---
    if (driveMode == MODE_DAILY && drainPhase == DRAIN_OFF &&
        millis() - lastDailyCheck > (dailyValveActive ? 100UL : 1000UL)) {
      lastDailyCheck = millis();
      serviceDailyMode();
    }

    // --- 2b. TOW CONTROL LOOP (50ms) - only when connected, after SET ---
    if (driveMode == MODE_TOW && deviceConnected && commandReceived && millis() - lastControlUpdate > 50) {
      lastControlUpdate = millis();

      // LEFT SIDE LOGIC (only if sensor is connected)
      if (leftPsi >= 0 && leftState != IDLE) {
        if (leftState == FILLING) {
          if (leftPsi >= targetLeftPsi) {
            leftState = IDLE;
            setValve(LEFT_AIR_IN_PIN, false);
            setValve(LEFT_AIR_OUT_PIN, false);
          } else {
            setValve(LEFT_AIR_IN_PIN, true);
            setValve(LEFT_AIR_OUT_PIN, false);
          }
        } else if (leftState == DEFLATING) {
          if (leftPsi <= targetLeftPsi) {
            leftState = IDLE;
            setValve(LEFT_AIR_IN_PIN, false);
            setValve(LEFT_AIR_OUT_PIN, false);
          } else {
            setValve(LEFT_AIR_IN_PIN, false);
            setValve(LEFT_AIR_OUT_PIN, true);
          }
        }
      } else {
        // No sensor or target reached - ensure solenoids are off
        setValve(LEFT_AIR_IN_PIN, false);
        setValve(LEFT_AIR_OUT_PIN, false);
      }

      // RIGHT SIDE LOGIC (only if sensor is connected)
      if (rightPsi >= 0 && rightState != IDLE) {
        if (rightState == FILLING) {
          if (rightPsi >= targetRightPsi) {
            rightState = IDLE;
            setValve(RIGHT_AIR_IN_PIN, false);
            setValve(RIGHT_AIR_OUT_PIN, false);
          } else {
            setValve(RIGHT_AIR_IN_PIN, true);
            setValve(RIGHT_AIR_OUT_PIN, false);
          }
        } else if (rightState == DEFLATING) {
          if (rightPsi <= targetRightPsi) {
            rightState = IDLE;
            setValve(RIGHT_AIR_IN_PIN, false);
            setValve(RIGHT_AIR_OUT_PIN, false);
          } else {
            setValve(RIGHT_AIR_IN_PIN, false);
            setValve(RIGHT_AIR_OUT_PIN, true);
          }
        }
      } else {
        // No sensor or target reached - ensure solenoids are off
        setValve(RIGHT_AIR_IN_PIN, false);
        setValve(RIGHT_AIR_OUT_PIN, false);
      }
    }
  }

  // --- 2c. TOW STATE TRANSITION LOGGING ---
  if (driveMode == MODE_TOW) {
    if (prevLeftState == IDLE && leftState != IDLE) {
      towStartMsL = millis();
      towFromPsiL = leftPsi;
    } else if (prevLeftState != IDLE && leftState == IDLE) {
      logEvent(String(prevLeftState == FILLING ? "TFILLL:" : "TDEFLL:") +
               String((millis() - towStartMsL) / 1000) + "s:" + String(towFromPsiL) + ">" + String(leftPsi));
    }
    if (prevRightState == IDLE && rightState != IDLE) {
      towStartMsR = millis();
      towFromPsiR = rightPsi;
    } else if (prevRightState != IDLE && rightState == IDLE) {
      logEvent(String(prevRightState == FILLING ? "TFILLR:" : "TDEFLR:") +
               String((millis() - towStartMsR) / 1000) + "s:" + String(towFromPsiR) + ">" + String(rightPsi));
    }
  }
  prevLeftState = leftState;
  prevRightState = rightState;

  // Persist valve counters at most every 10 min
  if (valveCountsDirty && millis() - lastCounterSave > 600000) {
    saveValveCounters();
  }

  // Handle disconnect. Advertising normally keeps running through
  // connections (onConnect restarts it), but not once MAX_CONN is reached —
  // so make sure we are discoverable again whenever a client leaves.
  int cc = connCount;
  if (cc < lastConnCount) {
      if (cc == 0) delay(500); // original settle time; never block while a client is still connected (TOW loop)
      pServer->startAdvertising();
      Serial.println("Start advertising");
  }
  lastConnCount = cc;
  if (!deviceConnected && oldDeviceConnected) {
      oldDeviceConnected = deviceConnected;
  }

  if (deviceConnected && !oldDeviceConnected) {
      oldDeviceConnected = deviceConnected;
      // Initialize targets to 0 when newly connected
      targetLeftPsi = 0;
      targetRightPsi = 0;
      leftState = IDLE;
      rightState = IDLE;
  }

  // --- 3. GRAPH STREAMING (line-based so rows can be filtered by epoch) ---
  if (isStreamingGraph && !fwReceiving) {
    String pkt = graphPendingLine;
    graphPendingLine = "";
    while (streamingFile && streamingFile.available() && pkt.length() < 160) {
      String line = streamingFile.readStringUntil('\n');
      line.trim();
      if (line.length() == 0) continue;
      if (strtoul(line.c_str(), NULL, 10) <= graphSinceEpoch) continue;
      line += "\n";
      if (pkt.length() + line.length() > 190) {
        graphPendingLine = line; // doesn't fit — goes in the next packet
        break;
      }
      pkt += line;
    }

    if (pkt.length() > 0) {
      pCharGraph->setValue((uint8_t*)pkt.c_str(), pkt.length());
      pCharGraph->notify();
      delay(20);
    } else {
      isStreamingGraph = false;
      if (streamingFile) streamingFile.close();
      pCharGraph->setValue("END");
      pCharGraph->notify();
      Serial.println("Finished streaming graph data.");
    }
  }

  // --- 4. DATA LOGGING (Every 60s; buffered in RAM until the clock is known) ---
  if (!fwReceiving && millis() - lastLogUpdate > 60000) {
    // Self-check: if this tick itself was starved (loop blocked, task
    // stuck), record how long — pins down history gaps definitively.
    unsigned long tickGapMs = millis() - lastLogUpdate;
    lastLogUpdate = millis();
    if (tickGapMs > 300000) {
      logEvent("LOGGAP:" + String(tickGapMs / 1000) + "s");
    }

    // In DAILY the meaningful "set" value is the hold target, not the
    // zeroed tow targets
    int setL = (driveMode == MODE_DAILY) ? dailyTargetPsi : targetLeftPsi;
    int setR = (driveMode == MODE_DAILY) ? dailyTargetPsi : targetRightPsi;

    if (!timeSet) {
      // No clock yet — ring-buffer the row, back-stamped at next TIME sync
      pendingRows[pendingRowHead] = {
        (uint32_t)millis(),
        (int16_t)(leftPsi >= 0 ? leftPsi : 0),
        (int16_t)(rightPsi >= 0 ? rightPsi : 0),
        (int16_t)(tankPsi >= 0 ? tankPsi : 0),
        (int16_t)setL, (int16_t)setR
      };
      pendingRowHead = (pendingRowHead + 1) % PENDING_ROWS_MAX;
      if (pendingRowCount < PENDING_ROWS_MAX) pendingRowCount++;
    } else {
      unsigned long currentEpoch = bootTimestamp + (millis() / 1000);

      // Rolling buffer: once the file passes the cap, drop the oldest half
      // instead of deleting the whole thing. Also check the last byte: a
      // power cut mid-write leaves a partial row with no newline, and
      // appending onto it would glue two rows together into a corrupt
      // timestamp.
      bool needsNewline = false;
      if (!isStreamingGraph) {
        File check = LittleFS.open("/history.csv", FILE_READ);
        if (check) {
          size_t sz = check.size();
          if (sz > 0) {
            check.seek(sz - 1);
            needsNewline = (check.read() != '\n');
          }
          check.close();
          if (sz > HISTORY_MAX_BYTES && !anyValveOpen()) {
            if (trimHistoryFile()) {
              Serial.println("History buffer full — oldest half dropped (or put off: a valve opened).");
            } else {
              LittleFS.remove("/history.csv");
              needsNewline = false;
              Serial.println("History trim failed — starting a fresh file.");
            }
          }
        }
      }

      File file = LittleFS.open("/history.csv", FILE_APPEND);
      if (file && needsNewline) file.print("\n");
      if (file) {
          char logStr[80];
          sprintf(logStr, "%lu,%d,%d,%d,%d,%d\n", currentEpoch,
                  leftPsi >= 0 ? leftPsi : 0,
                  rightPsi >= 0 ? rightPsi : 0,
                  tankPsi >= 0 ? tankPsi : 0,
                  setL,
                  setR);
          if (file.print(logStr) == 0) histWriteErrors++;
          file.close();
          Serial.print("Logged: ");
          Serial.print(logStr);
      } else {
          histWriteErrors++;
      }
    }
  }
}
