/*
  ESP32 door-lock controller.

  Responsibilities are deliberately kept local to the controller:
  - AS608 performs fingerprint matching and enrollment.
  - SIM900A accepts authorized SMS commands and reports failures.
  - LockController moves the servo and trusts only the limit switch.
  - MQTT synchronizes commands, status, and durable audit events.

  Libraries: WiFi, PubSubClient, ArduinoJson, ESP32Servo,
  LiquidCrystal_I2C, Adafruit Fingerprint Sensor.
*/

#include <ArduinoJson.h>
#include <LiquidCrystal_I2C.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Adafruit_Fingerprint.h>
#include <HardwareSerial.h>
#include <ESP32Servo.h>

#include "door_lock_config.h"

// ============================================================
// Lock types and state machine
// ============================================================

enum class LockState : uint8_t { UNKNOWN, LOCKED, UNLOCK_REQUESTED, UNLOCKED, LOCK_REQUESTED, FAULT };
enum class LockMode : uint8_t { NORMAL, LOCKDOWN, GUEST, MAINTENANCE };

const char *lockStateName(LockState state) {
  switch (state) {
    case LockState::LOCKED: return "LOCKED";
    case LockState::UNLOCK_REQUESTED: return "UNLOCK_REQUESTED";
    case LockState::UNLOCKED: return "UNLOCKED";
    case LockState::LOCK_REQUESTED: return "LOCK_REQUESTED";
    case LockState::FAULT: return "FAULT";
    default: return "UNKNOWN";
  }
}

const char *lockModeName(LockMode mode) {
  switch (mode) {
    case LockMode::LOCKDOWN: return "LOCKDOWN";
    case LockMode::GUEST: return "GUEST";
    case LockMode::MAINTENANCE: return "MAINTENANCE";
    default: return "NORMAL";
  }
}

bool parseLockMode(const String &value, LockMode &mode) {
  if (value == "NORMAL") mode = LockMode::NORMAL;
  else if (value == "LOCKDOWN") mode = LockMode::LOCKDOWN;
  else if (value == "GUEST") mode = LockMode::GUEST;
  else if (value == "MAINTENANCE") mode = LockMode::MAINTENANCE;
  else return false;
  return true;
}

// Moves the servo and waits for the physical limit switch to confirm the
// requested locked/unlocked position — the switch, never the servo command,
// is the sole source of truth. If the limit switch doesn't reach the
// expected stable state within LOCK_MOVE_TIMEOUT_MS, fail() sets FAULT.
//
// "LOCK FAULT" does NOT mean the servo or switch aren't wired: it means the
// servo moved (or tried to) but the limit switch never confirmed arrival in
// time. With wiring confirmed good, check in this order:
//   1. LOCKED_LIMIT_ACTIVE_LOW polarity — wrong setting makes the pin never
//      read as expected even though the switch itself works fine.
//   2. SERVO_LOCKED_ANGLE / SERVO_UNLOCKED_ANGLE calibration — servo must
//      physically travel far enough to trip the switch.
//   3. Servo power supply — undervoltage/brownout under load can stall the
//      servo before it reaches the target angle (don't power it from the
//      ESP32 3V3/5V pin under load; use a separate adequately-rated supply).
//   4. Mechanical binding/friction preventing full travel within the
//      timeout.
//   5. Switch chatter/bounce that never settles within LIMIT_DEBOUNCE_MS.
class LockController {
 public:
  void begin();
  void update();
  bool requestUnlock();
  bool requestLock();
  LockState state() const { return state_; }
  bool stateChanged();
  const String &fault() const { return fault_; }
  void runStartupServoTest();

 private:
  bool lockedLimitActive() const;
  void startMove(LockState requestedState, int angle);
  void fail(const String &reason);
  void setServoPower(bool on);
  void awaitServoPowerOn();

  Servo servo_;
  LockState state_ = LockState::UNKNOWN;
  String fault_;
  uint32_t moveStartedAt_ = 0;
  bool changed_ = true;
  bool lastRawLimit_ = false;
  bool stableLimit_ = false;
  uint32_t limitChangedAt_ = 0;
  bool servoPowered_ = false;
  uint32_t settledAt_ = 0;
};

// ============================================================
// Durable offline event queue
// ============================================================

class EventQueue {
 public:
  void begin() { preferences_.begin("event_queue", false); }
  bool enqueue(const String &eventId, const String &payload);
  bool peek(String &eventId, String &payload) const;
  bool acknowledge(const String &eventId);
  uint8_t depth() const;

 private:
  static constexpr uint8_t MAX_EVENTS = 8;
  String key(uint8_t index, const char *suffix) const { return String(index) + suffix; }
  uint8_t findIndex(const String &eventId) const;
  mutable Preferences preferences_;
};

HardwareSerial fingerprintSerial(2);
HardwareSerial gsmSerial(1);
Adafruit_Fingerprint fingerprint(&fingerprintSerial);
LiquidCrystal_I2C lcd(DoorLockConfig::LCD_ADDRESS, DoorLockConfig::LCD_COLUMNS, DoorLockConfig::LCD_ROWS);
Preferences fingerprintNames;
Preferences wifiPreferences;
Preferences devicePreferences;
Preferences smsPolicyPreferences;
LockController lockController;
EventQueue eventQueue;
WiFiClientSecure tlsClient;
PubSubClient mqtt(tlsClient);

bool fingerprintReady = false;
bool gsmReady = false;
bool lcdReady = false;
bool hasTemplates = false;
LockMode lockMode = LockMode::NORMAL;
String gsmLine;
String activeEmployeeId;
String activeEmployeeName;
bool accessEventSent = false;
uint32_t unlockStartedAt = 0;
uint32_t lastWifiAttempt = 0;
uint32_t lastMqttAttempt = 0;
uint32_t lastHeartbeat = 0;
uint32_t gsmNotBeforeMs = 0;   // Power-on settle gate; no probing before this.

// Simplified GSM handshake/state machine -- mirrors the independently
// verified-reliable reference test code (sim900aTestCode.ino): just two
// setup commands, then the module pushes full SMS content directly to the
// serial line (AT+CNMI=2,2,...) so no separate AT+CMGR fetch or AT+CREG?
// registration polling is needed. Still fully non-blocking: each step sends
// at most one command and returns immediately.
enum class GsmStep : uint8_t { SETTLE, SEND_CMGF, WAIT_CMGF, SEND_CNMI, WAIT_CNMI, READY, RETRY_WAIT };
GsmStep gsmStep = GsmStep::SETTLE;
String gsmPendingResponse;
uint32_t gsmStepDeadline = 0;
uint32_t gsmNextAttemptAt = 0;
String configuredWifiSsid;
String configuredWifiPassword;
int lastDisplayedWifiStatus = -1;
String smsPolicyPhones[8];
uint8_t smsPolicyCount = 0;
bool smsPolicyReceived = false;

// Idle-screen state: line 1 marquee position/text and a rotating set of
// "needs attention" notices shown flashing on line 2 when nothing else is
// being displayed. A transient message (set via showLcd) temporarily takes
// over both lines and the idle screen resumes once it has been held long
// enough.
bool lcdIdleActive = true;
uint32_t transientShownAt = 0;
String marqueeText;
int marqueeOffset = 0;
uint32_t lastMarqueeStepAt = 0;
uint32_t lastIdleStatusRotateAt = 0;
uint32_t lastIdleBlinkToggleAt = 0;
bool idleStatusVisible = true;
uint8_t idleStatusIndex = 0;
String lastRenderedLine1;
String lastRenderedLine2;

// Declarations for display helpers used by the connectivity routines below.
String fitLcdLine(String text);
void showLcd(const String &line1, const String &line2 = "");
void showLcdMomentary(const String &line1, const String &line2 = "");
void resumeIdleDisplay();
void collectIdleStatusMessages(String messages[], uint8_t &count);
void updateIdleDisplay();
void handleSms(const String &sender, String command);

bool isAuthorizedSmsSender(const String &sender) {
  if (!smsPolicyReceived || smsPolicyCount == 0) return true;
  for (uint8_t index = 0; index < smsPolicyCount; index++) {
    if (sender == smsPolicyPhones[index]) return true;
  }
  return false;
}

void loadSmsPolicy() {
  smsPolicyPreferences.begin("sms_policy", false);
  smsPolicyCount = smsPolicyPreferences.getUChar("count", 0);
  if (smsPolicyCount > 8) smsPolicyCount = 0;
  for (uint8_t index = 0; index < smsPolicyCount; index++) {
    smsPolicyPhones[index] = smsPolicyPreferences.getString((String("phone") + index).c_str(), "");
  }
  smsPolicyReceived = smsPolicyPreferences.getBool("received", false);
}

void saveSmsPolicy() {
  smsPolicyPreferences.putUChar("count", smsPolicyCount);
  smsPolicyPreferences.putBool("received", true);
  for (uint8_t index = 0; index < smsPolicyCount; index++) {
    smsPolicyPreferences.putString((String("phone") + index).c_str(), smsPolicyPhones[index]);
  }
  for (uint8_t index = smsPolicyCount; index < 8; index++) {
    smsPolicyPreferences.remove((String("phone") + index).c_str());
  }
  smsPolicyReceived = true;
}

// -------------------- LockController implementation --------------------

void LockController::begin() {
  pinMode(DoorLockConfig::LOCKED_LIMIT_PIN, INPUT_PULLUP);
  pinMode(DoorLockConfig::SERVO_POWER_RELAY_PIN, OUTPUT);
  setServoPower(false);  // servo draws no power until a move is commanded

  // Explicitly allocate all four LEDC timers up front, matching the official
  // ESP32Servo "Sweep" example. Without this, attach() can silently fail on
  // some ESP32 Arduino core 3.x builds (no servo movement, no error) if the
  // PWM timer pool gets left in an inconsistent auto-allocation state. The
  // PWM signal pin is attached once here and stays attached permanently --
  // only the relay gates whether the servo actually has power to respond.
  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  ESP32PWM::allocateTimer(2);
  ESP32PWM::allocateTimer(3);
  servo_.setPeriodHertz(50);
  const int channel = servo_.attach(DoorLockConfig::SERVO_PIN);
  if (channel == 0 || !servo_.attached()) {
    // attach() returns 0 / attached() is false when the PWM channel/timer
    // couldn't be allocated (e.g. wrong pin, all channels in use). Every
    // subsequent write() is silently ignored by the library in that case,
    // which looks exactly like "servo doesn't move" with no other symptom.
    Serial.println(F("SERVO ATTACH FAILED: check SERVO_PIN and PWM channel availability."));
  } else {
    Serial.print(F("Servo attached on pin "));
    Serial.print(DoorLockConfig::SERVO_PIN);
    Serial.print(F(", channel "));
    Serial.println(channel);
  }

  if (DoorLockConfig::SERVO_STARTUP_TEST_ENABLED) {
    // The only time the servo powers up outside of an actual lock/unlock
    // command: a quick visual liveness check at boot.
    setServoPower(true);
    awaitServoPowerOn();
    runStartupServoTest();
    setServoPower(false);
  } else {
    setServoPower(true);
    awaitServoPowerOn();
    servo_.write(DoorLockConfig::SERVO_LOCKED_ANGLE);
    setServoPower(false);
  }

  lastRawLimit_ = lockedLimitActive();
  stableLimit_ = lastRawLimit_;
  limitChangedAt_ = millis();
  state_ = stableLimit_ ? LockState::LOCKED : LockState::UNLOCKED;
  changed_ = true;
}

// Switches the servo's power-supply relay on/off. The PWM signal pin stays
// attached and driven at all times regardless of this state -- only the
// servo's motor power is gated, so it draws zero current whenever it isn't
// actively moving.
void LockController::setServoPower(bool on) {
  digitalWrite(DoorLockConfig::SERVO_POWER_RELAY_PIN,
               (on == DoorLockConfig::SERVO_POWER_RELAY_ACTIVE_HIGH) ? HIGH : LOW);
  servoPowered_ = on;
}

// Blocks briefly after powering the servo on so its motor driver/electronics
// have time to boot before the first write() of a move is issued. Bounded
// and only invoked right at the start of a move/startup test, consistent
// with the existing blocking-delay pattern used by runStartupServoTest().
void LockController::awaitServoPowerOn() {
  delay(DoorLockConfig::SERVO_POWER_ON_SETTLE_MS);
}

// One-time diagnostic sweep run at boot: moves the servo through unlocked ->
// locked so an installer can visually confirm it's alive and wired to the
// right pin before the limit switch takes over as the source of truth. This
// intentionally uses blocking delay() since it only runs once during setup()
// before the rest of the system (Wi-Fi/GSM/MQTT/fingerprint polling) needs
// the main loop to be responsive.
void LockController::runStartupServoTest() {
  servo_.write(DoorLockConfig::SERVO_UNLOCKED_ANGLE);
  delay(DoorLockConfig::SERVO_STARTUP_TEST_SETTLE_MS);
  servo_.write(DoorLockConfig::SERVO_LOCKED_ANGLE);
  delay(DoorLockConfig::SERVO_STARTUP_TEST_SETTLE_MS);
}

bool LockController::lockedLimitActive() const {
  const bool raw = digitalRead(DoorLockConfig::LOCKED_LIMIT_PIN) == HIGH;
  return DoorLockConfig::LOCKED_LIMIT_ACTIVE_LOW ? !raw : raw;
}

void LockController::update() {
  const uint32_t now = millis();
  const bool rawLimit = lockedLimitActive();
  if (rawLimit != lastRawLimit_) { lastRawLimit_ = rawLimit; limitChangedAt_ = now; }
  if (rawLimit != stableLimit_ && now - limitChangedAt_ >= DoorLockConfig::LIMIT_DEBOUNCE_MS) {
    stableLimit_ = rawLimit;
    if (state_ == LockState::LOCK_REQUESTED && stableLimit_) { state_ = LockState::LOCKED; fault_ = ""; changed_ = true; settledAt_ = now; }
    if (state_ == LockState::UNLOCK_REQUESTED && !stableLimit_) { state_ = LockState::UNLOCKED; fault_ = ""; changed_ = true; settledAt_ = now; }
  }
  // De-energize once settled at the target, holding power for
  // SERVO_POWER_OFF_DELAY_MS after the limit switch confirmed arrival so the
  // servo doesn't get cut mid-settle.
  if (servoPowered_ && (state_ == LockState::LOCKED || state_ == LockState::UNLOCKED) &&
      now - settledAt_ >= DoorLockConfig::SERVO_POWER_OFF_DELAY_MS) {
    setServoPower(false);
  }
  if ((state_ == LockState::LOCK_REQUESTED || state_ == LockState::UNLOCK_REQUESTED) &&
      now - moveStartedAt_ >= DoorLockConfig::LOCK_MOVE_TIMEOUT_MS) {
    const int targetAngle = state_ == LockState::LOCK_REQUESTED ? DoorLockConfig::SERVO_LOCKED_ANGLE
                                                                  : DoorLockConfig::SERVO_UNLOCKED_ANGLE;
    Serial.print(F("LOCK FAULT: raw_limit="));
    Serial.print(rawLimit ? F("LOCKED") : F("UNLOCKED"));
    Serial.print(F(" stable_limit="));
    Serial.print(stableLimit_ ? F("LOCKED") : F("UNLOCKED"));
    Serial.print(F(" target_angle="));
    Serial.println(targetAngle);
    fail(stableLimit_ ? "Unlock limit timeout" : "Lock limit timeout");
    // Cut servo power on fault too -- no point holding it energized once
    // we've given up on this move; a fresh command will re-energize it.
    setServoPower(false);
  }
}

void LockController::startMove(LockState requestedState, int angle) {
  setServoPower(true);
  awaitServoPowerOn();
  servo_.write(angle);
  state_ = requestedState;
  moveStartedAt_ = millis();
  changed_ = true;
}

bool LockController::requestUnlock() {
  if (state_ != LockState::LOCKED) return state_ == LockState::UNLOCKED;
  fault_ = "";
  startMove(LockState::UNLOCK_REQUESTED, DoorLockConfig::SERVO_UNLOCKED_ANGLE);
  return true;
}

bool LockController::requestLock() {
  if (state_ != LockState::UNLOCKED) return state_ == LockState::LOCKED;
  fault_ = "";
  startMove(LockState::LOCK_REQUESTED, DoorLockConfig::SERVO_LOCKED_ANGLE);
  return true;
}

void LockController::fail(const String &reason) { state_ = LockState::FAULT; fault_ = reason; changed_ = true; }

bool LockController::stateChanged() {
  const bool result = changed_;
  changed_ = false;
  return result;
}

// -------------------- EventQueue implementation --------------------

uint8_t EventQueue::findIndex(const String &eventId) const {
  for (uint8_t index = 0; index < MAX_EVENTS; index++) {
    if (preferences_.getString(key(index, "_id").c_str(), "") == eventId) return index;
  }
  return MAX_EVENTS;
}

bool EventQueue::enqueue(const String &eventId, const String &payload) {
  if (eventId.length() == 0 || payload.length() == 0 || findIndex(eventId) < MAX_EVENTS) return eventId.length() > 0;
  for (uint8_t index = 0; index < MAX_EVENTS; index++) {
    if (preferences_.getString(key(index, "_id").c_str(), "").length() == 0) {
      preferences_.putString(key(index, "_id").c_str(), eventId);
      preferences_.putString(key(index, "_body").c_str(), payload);
      return true;
    }
  }
  return false;
}

bool EventQueue::peek(String &eventId, String &payload) const {
  for (uint8_t index = 0; index < MAX_EVENTS; index++) {
    eventId = preferences_.getString(key(index, "_id").c_str(), "");
    if (eventId.length() > 0) { payload = preferences_.getString(key(index, "_body").c_str(), ""); return payload.length() > 0; }
  }
  eventId = ""; payload = ""; return false;
}

bool EventQueue::acknowledge(const String &eventId) {
  const uint8_t index = findIndex(eventId);
  if (index >= MAX_EVENTS) return false;
  preferences_.remove(key(index, "_id").c_str());
  preferences_.remove(key(index, "_body").c_str());
  return true;
}

uint8_t EventQueue::depth() const {
  uint8_t count = 0;
  for (uint8_t index = 0; index < MAX_EVENTS; index++) {
    if (preferences_.getString(key(index, "_id").c_str(), "").length() > 0) count++;
  }
  return count;
}

void loadWifiCredentials() {
  wifiPreferences.begin("wifi_config", false);
  configuredWifiSsid = wifiPreferences.getString("ssid", DoorLockConfig::WIFI_SSID);
  configuredWifiPassword = wifiPreferences.getString("password", DoorLockConfig::WIFI_PASSWORD);
}

bool saveWifiCredentials(const String &ssid, const String &password) {
  if (ssid.length() == 0 || ssid.length() > 32 || password.length() > 63) return false;
  if (wifiPreferences.putString("ssid", ssid) == 0) return false;
  if (wifiPreferences.putString("password", password) == 0 && password.length() > 0) return false;
  configuredWifiSsid = ssid;
  configuredWifiPassword = password;
  WiFi.disconnect(true, true);
  lastWifiAttempt = 0;
  return true;
}

// Reverts to the hardcoded default network in door_lock_config.h, clearing
// whatever was saved to flash via a prior SETWIFI command.
void resetWifiCredentialsToDefault() {
  wifiPreferences.remove("ssid");
  wifiPreferences.remove("password");
  configuredWifiSsid = DoorLockConfig::WIFI_SSID;
  configuredWifiPassword = DoorLockConfig::WIFI_PASSWORD;
  WiFi.disconnect(true, true);
  lastWifiAttempt = 0;
}

void loadDeviceMode() {
  devicePreferences.begin("device_config", false);
  const String savedMode = devicePreferences.getString("mode", "NORMAL");
  LockMode restoredMode;
  if (parseLockMode(savedMode, restoredMode)) lockMode = restoredMode;
}

void saveDeviceMode(LockMode mode) {
  devicePreferences.putString("mode", lockModeName(mode));
}

// Non-blocking helper: drains any bytes currently sitting in the GSM UART,
// feeding whichever handshake step is waiting on a plain response, while
// also accumulating full lines to catch the module's unsolicited SMS push.
// With AT+CNMI=2,2,0,0,0 (set below) the module sends the full message
// straight to the serial line -- no AT+CMGR fetch needed:
//   +CMT: "+639171234567","","24/01/01,12:00:00+32"
//   <message body>
// The header line's first quoted field is the sender; the following
// non-empty line is the body.
String gsmSmsSender;
bool gsmAwaitingSmsBody = false;

void pumpGsmSerial() {
  while (gsmSerial.available()) {
    const char character = (char)gsmSerial.read();
    gsmPendingResponse += character;
    if (character == '\n') {
      gsmLine.trim();
      if (gsmLine.startsWith("+CMT:")) {
        const int first = gsmLine.indexOf('"');
        const int second = gsmLine.indexOf('"', first + 1);
        gsmSmsSender = (first >= 0 && second > first) ? gsmLine.substring(first + 1, second) : "";
        gsmAwaitingSmsBody = true;
      } else if (gsmAwaitingSmsBody && gsmLine.length() > 0) {
        handleSms(gsmSmsSender, gsmLine);
        gsmAwaitingSmsBody = false;
      }
      gsmLine = "";
    } else if (character != '\r') {
      gsmLine += character;
    }
  }
}

// Sends a single-line AT command and arms a bounded deadline for the
// response. Does not block -- the caller's WAIT_* step checks
// gsmPendingResponse / the deadline on a later maintainGsm() call.
void sendGsmCommandAsync(const String &command) {
  gsmPendingResponse = "";
  while (gsmSerial.available()) gsmSerial.read();  // discard stale bytes only, no wait
  gsmSerial.println(command);
  gsmStepDeadline = millis() + DoorLockConfig::GSM_COMMAND_TIMEOUT_MS;
}

void sendSms(const String &phone, const String &message) {
  // Note: this is intentionally still a short blocking send (SMS submission
  // itself, not the readiness handshake) -- it's only invoked in response to
  // an already-processed inbound SMS/dashboard action, not from the main
  // polling path, so it doesn't stall fingerprint/Wi-Fi/MQTT on every loop().
  if (!gsmReady || phone.length() == 0) return;
  while (gsmSerial.available()) gsmSerial.read();
  gsmSerial.print(F("AT+CMGS=\"")); gsmSerial.print(phone); gsmSerial.println(F("\""));
  delay(300);
  gsmSerial.print(message); gsmSerial.write(26);
  String response;
  const uint32_t started = millis();
  while (millis() - started < 10000) {
    while (gsmSerial.available()) response += (char)gsmSerial.read();
    if (response.indexOf("OK") >= 0 || response.indexOf("ERROR") >= 0) break;
    delay(2);
  }
  if (response.indexOf("OK") < 0) gsmReady = false;
}

void queueSmsEvent(const String &sender, const String &command, bool accepted, const String &reason) {
  const String eventId = newId("sms");
  StaticJsonDocument<512> document;
  document["event_id"] = eventId;
  document["event_type"] = "sms_command";
  document["from_phone"] = sender;
  document["command_raw"] = command;
  document["accepted"] = accepted;
  document["reason"] = reason;
  document["device_id"] = DoorLockConfig::DEVICE_ID;
  document["device_timestamp"] = String(millis());
  String payload;
  serializeJson(document, payload);
  queueEvent(payload, eventId);
}

void handleSms(const String &sender, String command) {
  command.trim();
  String normalized = command;
  normalized.toUpperCase();
  if (!isAuthorizedSmsSender(sender)) {
    queueSmsEvent(sender, command, false, "Sender is not assigned in dashboard");
    return;
  }
  if (normalized == "STATUS") {
    publishStatus();
    sendSms(sender, String("LOCK:") + lockStateName(lockController.state()) + ", MODE:" + lockModeName(lockMode));
    queueSmsEvent(sender, command, true, "Status returned");
  } else if (normalized.startsWith("SETWIFI ")) {
    const int divider = command.indexOf('|');
    const String ssid = divider > 8 ? command.substring(8, divider) : "";
    const String password = divider > 8 ? command.substring(divider + 1) : "";
    const bool accepted = divider > 8 && saveWifiCredentials(ssid, password);
    sendSms(sender, accepted ? "WIFI SETTINGS SAVED" : "INVALID WIFI SETTINGS");
    queueSmsEvent(sender, command, accepted, accepted ? "Wi-Fi settings saved" : "Invalid Wi-Fi settings");
  } else if (normalized == "LOCK") {
    const bool accepted = lockController.requestLock();
    sendSms(sender, accepted ? "LOCK REQUESTED" : "LOCK NOT AVAILABLE");
    queueSmsEvent(sender, command, accepted, accepted ? "Lock requested" : "Invalid physical state");
  } else if (normalized == "UNLOCK" && lockMode != LockMode::LOCKDOWN) {
    const bool accepted = lockController.requestUnlock();
    unlockStartedAt = millis();
    sendSms(sender, accepted ? "UNLOCK REQUESTED" : "UNLOCK NOT AVAILABLE");
    queueSmsEvent(sender, command, accepted, accepted ? "Unlock requested" : "Invalid physical state");
  } else if (normalized == "WIFISTATUS") {
    // Reports the currently stored SSID (never the password) plus live
    // connection state, so a user can confirm what's saved without guessing.
    const String ssidReport = configuredWifiSsid.length() > 0 ? configuredWifiSsid : "(not set)";
    const String connReport = configuredWifiSsid.length() == 0 ? "NOT SET" : (WiFi.status() == WL_CONNECTED ? "CONNECTED" : "NOT CONNECTED");
    sendSms(sender, "WIFI SSID:" + ssidReport + ", " + connReport);
    queueSmsEvent(sender, command, true, "Wi-Fi status reported");
  } else if (normalized == "RESETWIFI") {
    // Reverts to the hardcoded default network in door_lock_config.h,
    // discarding any SETWIFI override saved to flash.
    resetWifiCredentialsToDefault();
    sendSms(sender, "WIFI RESET TO DEFAULT");
    queueSmsEvent(sender, command, true, "Wi-Fi credentials reset to firmware default");
  } else {
    sendSms(sender, "STATUS, LOCK, UNLOCK, SETWIFI ssid|password, WIFISTATUS, RESETWIFI");
    queueSmsEvent(sender, command, false, "Unknown or blocked command");
  }
}


// GSM (SIM900A) setup -- simplified, fully non-blocking two-step sequence
// matching the independently verified-reliable reference test code:
//   SETTLE (power-on grace period) -> SEND_CMGF/WAIT_CMGF (text-mode SMS)
//   -> SEND_CNMI/WAIT_CNMI (push full SMS content directly, no AT+CMGR
//   fetch needed) -> READY. No AT/ATE0 probing and no AT+CREG? polling --
// once the two setup commands are accepted the module is considered ready
// to receive SMS. Any WAIT_* step that times out falls back to RETRY_WAIT,
// which waits GSM_RETRY_INTERVAL_MS before restarting from SEND_CMGF. Each
// step sends at most one command and returns immediately -- no delay()/
// busy-wait anywhere, so fingerprint/Wi-Fi/MQTT polling never stalls
// waiting on GSM.
void maintainGsm() {
  const uint32_t now = millis();

  // Always drain whatever bytes are waiting, regardless of step, so
  // incoming SMS pushes are never lost even mid-setup.
  pumpGsmSerial();

  switch (gsmStep) {
    case GsmStep::SETTLE:
      if (now < gsmNotBeforeMs) return;
      gsmStep = GsmStep::SEND_CMGF;
      return;

    case GsmStep::SEND_CMGF:
      sendGsmCommandAsync("AT+CMGF=1");
      gsmStep = GsmStep::WAIT_CMGF;
      return;
    case GsmStep::WAIT_CMGF:
      if (gsmPendingResponse.indexOf("OK") >= 0) { gsmStep = GsmStep::SEND_CNMI; return; }
      if (now >= gsmStepDeadline) { Serial.println(F("GSM: AT+CMGF=1 failed.")); gsmStep = GsmStep::RETRY_WAIT; }
      return;

    case GsmStep::SEND_CNMI:
      sendGsmCommandAsync("AT+CNMI=2,2,0,0,0");
      gsmStep = GsmStep::WAIT_CNMI;
      return;
    case GsmStep::WAIT_CNMI:
      if (gsmPendingResponse.indexOf("OK") >= 0) {
        gsmReady = true;
        Serial.println(F("GSM ready: SMS reception enabled."));
        gsmStep = GsmStep::READY;
        return;
      }
      if (now >= gsmStepDeadline) { Serial.println(F("GSM: AT+CNMI failed.")); gsmStep = GsmStep::RETRY_WAIT; }
      return;

    case GsmStep::READY:
      // Steady state: pumpGsmSerial() above already handles incoming SMS
      // pushes. Nothing further to do here.
      return;

    case GsmStep::RETRY_WAIT:
      gsmReady = false;
      if (gsmNextAttemptAt == 0) gsmNextAttemptAt = now + DoorLockConfig::GSM_RETRY_INTERVAL_MS;
      if (now < gsmNextAttemptAt) return;  // still cooling down before next attempt
      gsmNextAttemptAt = 0;
      gsmStep = GsmStep::SETTLE;
      gsmNotBeforeMs = now;  // SETTLE step re-checks immediately (already past power-on)
      return;
  }
}


void maintainWifi() {
  const int currentStatus = static_cast<int>(WiFi.status());
  if (configuredWifiSsid.length() == 0) {
    // No SSID configured: nothing to attempt. The idle screen rotates in a
    // "WIFI NOT SET" notice on its own; no need to hold the LCD here.
    lastDisplayedWifiStatus = -2;
    return;
  }

  if (currentStatus == WL_CONNECTED) {
    if (lastDisplayedWifiStatus != currentStatus) {
      showLcdMomentary("WIFI CONNECTED", fitLcdLine(configuredWifiSsid));
      Serial.print(F("Wi-Fi connected: ")); Serial.println(WiFi.localIP());
      lastDisplayedWifiStatus = currentStatus;
    }
    return;
  }

  if (lastDisplayedWifiStatus != currentStatus) {
    showLcdMomentary(currentStatus == WL_IDLE_STATUS ? "WIFI CONNECTING" : "WIFI OFFLINE", "RETRYING...");
    lastDisplayedWifiStatus = currentStatus;
  }

  if (millis() - lastWifiAttempt < DoorLockConfig::MQTT_RETRY_INTERVAL_MS) return;
  lastWifiAttempt = millis();
  WiFi.mode(WIFI_STA);
  WiFi.begin(configuredWifiSsid.c_str(), configuredWifiPassword.c_str());
  lastDisplayedWifiStatus = WL_IDLE_STATUS;
}

String fitLcdLine(String text) {
  text.replace("\r", "");
  text.replace("\n", "");
  if (text.length() > DoorLockConfig::LCD_COLUMNS) text = text.substring(0, DoorLockConfig::LCD_COLUMNS);
  return text;
}

// Renders directly, bypassing the idle marquee/status rotation. Used by the
// idle-display engine itself; other call sites should prefer showLcd()/
// showLcdMomentary() so the idle screen resumes correctly afterward.
void renderLcd(const String &line1, const String &line2) {
  if (!lcdReady) return;
  const String fitted1 = fitLcdLine(line1);
  const String fitted2 = fitLcdLine(line2);
  if (fitted1 == lastRenderedLine1 && fitted2 == lastRenderedLine2) return;
  lcd.setCursor(0, 0); lcd.print("                ");
  lcd.setCursor(0, 1); lcd.print("                ");
  lcd.setCursor(0, 0); lcd.print(fitted1);
  lcd.setCursor(0, 1); lcd.print(fitted2);
  lastRenderedLine1 = fitted1;
  lastRenderedLine2 = fitted2;
}

// Displays a message that stays until explicitly replaced (e.g. enrollment
// prompts that block while waiting on the sensor). Disables the idle screen.
void showLcd(const String &line1, const String &line2) {
  lcdIdleActive = false;
  renderLcd(line1, line2);
}

// Displays a message for a short hold time, then automatically returns to
// the idle marquee/status screen. Used for transient status updates (Wi-Fi
// state changes, access results, faults) so the idle screen isn't stuck off.
void showLcdMomentary(const String &line1, const String &line2) {
  lcdIdleActive = false;
  transientShownAt = millis();
  renderLcd(line1, line2);
}

void resumeIdleDisplay() {
  lcdIdleActive = true;
  marqueeOffset = 0;
  lastMarqueeStepAt = millis();
  lastIdleStatusRotateAt = 0;   // Force immediate re-selection of a notice.
  lastIdleBlinkToggleAt = millis();
  idleStatusVisible = true;
  lastRenderedLine1 = "";
  lastRenderedLine2 = "";
}

// Gathers the "needs attention" notices relevant right now. Only messages
// for actual problems are included; a fully healthy device shows no notice.
void collectIdleStatusMessages(String messages[], uint8_t &count) {
  count = 0;
  if (configuredWifiSsid.length() == 0) {
    messages[count++] = "WIFI NOT SET";
  } else if (WiFi.status() != WL_CONNECTED) {
    messages[count++] = "WIFI OFFLINE";
  }
  if (!gsmReady) {
    messages[count++] = "SMS OFFLINE";
  }
  if (lockController.state() == LockState::FAULT) {
    messages[count++] = "LOCK FAULT";
  }
  if (lockMode == LockMode::LOCKDOWN) {
    messages[count++] = "LOCKDOWN MODE";
  }
  if (!mqtt.connected()) {
    messages[count++] = "SERVER OFFLINE";
  }
}

// Drives the idle screen: a right-to-left scrolling marquee on line 1 and a
// rotating, flashing "needs attention" notice on line 2. Non-blocking; must
// be called frequently from the main loop.
void updateIdleDisplay() {
  if (!lcdReady) return;

  // A transient message (showLcdMomentary) holds the screen briefly before
  // the idle screen takes back over.
  if (!lcdIdleActive) {
    if (millis() - transientShownAt < DoorLockConfig::LCD_TRANSIENT_HOLD_MS) return;
    resumeIdleDisplay();
  }

  const uint32_t now = millis();

  // Line 1: right-to-left scrolling marquee, wrapping around continuously.
  if (marqueeText.length() == 0) {
    marqueeText = String(DoorLockConfig::IDLE_MARQUEE_TEXT);
    // Pad with separator + blanks so the wrap-around looks continuous.
    marqueeText += "   ";
  }
  if (now - lastMarqueeStepAt >= DoorLockConfig::MARQUEE_SCROLL_INTERVAL_MS) {
    lastMarqueeStepAt = now;
    marqueeOffset = (marqueeOffset + 1) % marqueeText.length();
  }
  String scrolled = marqueeText.substring(marqueeOffset) + marqueeText.substring(0, marqueeOffset);
  const String line1 = fitLcdLine(scrolled);

  // Line 2: rotate through active notices every few seconds, flashing.
  String messages[8];
  uint8_t messageCount = 0;
  collectIdleStatusMessages(messages, messageCount);

  String line2;
  if (messageCount > 0) {
    if (idleStatusIndex >= messageCount) idleStatusIndex = 0;
    if (now - lastIdleStatusRotateAt >= DoorLockConfig::IDLE_STATUS_ROTATE_INTERVAL_MS) {
      lastIdleStatusRotateAt = now;
      idleStatusIndex = (idleStatusIndex + 1) % messageCount;
    }
    if (now - lastIdleBlinkToggleAt >= DoorLockConfig::IDLE_STATUS_BLINK_INTERVAL_MS) {
      lastIdleBlinkToggleAt = now;
      idleStatusVisible = !idleStatusVisible;
    }
    line2 = idleStatusVisible ? messages[idleStatusIndex] : "";
  } else {
    idleStatusVisible = true;
  }

  renderLcd(line1, line2);
}

String newId(const char *prefix) {
  return String(prefix) + "-" + String(millis(), HEX) + "-" + String((uint32_t)esp_random(), HEX);
}

String eventPayload(const String &eventId, const char *eventType, const String &detail,
                    const String &employeeId = "", bool success = true) {
  StaticJsonDocument<512> document;
  document["event_id"] = eventId;
  document["event_type"] = eventType;
  document["device_id"] = DoorLockConfig::DEVICE_ID;
  document["detail"] = detail;
  document["success"] = success;
  document["lock_state"] = lockStateName(lockController.state());
  document["mode"] = lockModeName(lockMode);
  document["device_timestamp"] = String(millis());
  if (employeeId.length() > 0) document["employee_id"] = employeeId;
  String output;
  serializeJson(document, output);
  return output;
}

void queueEvent(const String &payload, const String &eventId) {
  if (!eventQueue.enqueue(eventId, payload)) {
    showLcdMomentary("EVENT QUEUE FULL", "CHECK MQTT");
    Serial.println(F("Event queue full; event was not persisted."));
  }
}

void queueNewEvent(const char *eventType, const String &detail, const String &employeeId = "", bool success = true) {
  const String eventId = newId("event");
  queueEvent(eventPayload(eventId, eventType, detail, employeeId, success), eventId);
}

void publishStatus() {
  if (!mqtt.connected()) return;
  StaticJsonDocument<512> document;
  document["device_id"] = DoorLockConfig::DEVICE_ID;
  document["lock_state"] = lockStateName(lockController.state());
  document["mode"] = lockModeName(lockMode);
  document["connectivity"] = WiFi.status() == WL_CONNECTED ? "online" : "offline";
  document["queue_depth"] = eventQueue.depth();
  document["fingerprint_ready"] = fingerprintReady;
  document["gsm_ready"] = gsmReady;
  document["reported_at"] = String(millis());
  String output;
  serializeJson(document, output);
  mqtt.publish((String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/status").c_str(), output.c_str(), true);
}

void publishQueuedEvents() {
  if (!mqtt.connected()) return;
  String eventId;
  String payload;
  if (!eventQueue.peek(eventId, payload)) return;
  const String topic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/events";
  if (mqtt.publish(topic.c_str(), payload.c_str(), false)) lastHeartbeat = millis();
}

void mqttCallback(char *topic, byte *message, unsigned int length) {
  String body;
  body.reserve(length + 1);
  for (unsigned int index = 0; index < length; index++) body += (char)message[index];

  const String ackPrefix = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/ack/";
  if (String(topic).startsWith(ackPrefix)) {
    eventQueue.acknowledge(String(topic).substring(ackPrefix.length()));
    publishStatus();
    return;
  }

  StaticJsonDocument<512> document;
  if (deserializeJson(document, body) != DeserializationError::Ok) return;
  const char *type = document["type"] | "";
  if (strcmp(type, "SMS_POLICY") == 0) {
    smsPolicyCount = 0;
    for (JsonVariant phone : document["phones"].as<JsonArray>()) {
      if (smsPolicyCount >= 8) break;
      const String value = phone.as<String>();
      if (value.length() > 0) smsPolicyPhones[smsPolicyCount++] = value;
    }
    saveSmsPolicy();
  } else if (strcmp(type, "STATUS_REQUEST") == 0) {
    publishStatus();
  } else if (strcmp(type, "REGISTER") == 0) {
    const String employeeId = document["employee_id"] | (document["emp_id"] | "");
    const String name = document["name"] | "Unknown";
    uint16_t slot = 0;
    const bool success = enrollFingerprint(name, slot);
    queueNewEvent(success ? "enrollment_success" : "enrollment_failed",
                  success ? "Fingerprint enrolled" : "Fingerprint enrollment failed", employeeId, success);
    publishStatus();
  } else if (strcmp(type, "MODE") == 0) {
    LockMode requestedMode;
    String mode = document["mode"] | "";
    if (parseLockMode(mode, requestedMode)) {
      lockMode = requestedMode;
      saveDeviceMode(lockMode);
      publishStatus();
      queueNewEvent("dashboard_command", "Mode changed to " + mode);
    }
  } else if (strcmp(type, "LOCK") == 0) {
    lockController.requestLock();
  } else if (strcmp(type, "UNLOCK") == 0 && lockMode != LockMode::LOCKDOWN) {
    activeEmployeeId = document["employee_id"] | "";
    activeEmployeeName = document["issued_by"] | "dashboard";
    unlockStartedAt = millis();
    lockController.requestUnlock();
  }
}

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (strlen(DoorLockConfig::MQTT_HOST) == 0) return;  // Not configured yet; nothing to attempt.
  if (mqtt.connected()) {
    mqtt.loop();
    publishQueuedEvents();
    return;
  }
  if (millis() - lastMqttAttempt < DoorLockConfig::MQTT_RETRY_INTERVAL_MS) return;
  lastMqttAttempt = millis();
  const String commandTopic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/commands";
  const String ackTopic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/ack/+";
  if (mqtt.connect((String("door-lock-") + DoorLockConfig::DEVICE_ID).c_str(), DoorLockConfig::MQTT_USERNAME,
                  DoorLockConfig::MQTT_PASSWORD)) {
    mqtt.subscribe(commandTopic.c_str(), 1);
    mqtt.subscribe(ackTopic.c_str(), 1);
    publishStatus();
  }
}

String slotName(uint16_t slot) { return fingerprintNames.getString(String(slot).c_str(), ""); }

int findFreeSlot() {
  if (!fingerprintReady) return 0;
  fingerprint.getParameters();
  const uint16_t maximum = min((uint16_t) fingerprint.capacity, (uint16_t) 127);
  for (uint16_t slot = 1; slot <= maximum; slot++) {
    if (fingerprint.loadModel(slot) != FINGERPRINT_OK) return slot;
  }
  return 0;
}

bool enrollFingerprint(const String &name, uint16_t &slot) {
  slot = findFreeSlot();
  if (slot == 0) return false;
  showLcd("ENROLL", "PLACE FINGER");
  uint32_t started = millis();
  while (millis() - started < 30000 && fingerprint.getImage() != FINGERPRINT_OK) delay(80);
  if (millis() - started >= 30000 || fingerprint.image2Tz(1) != FINGERPRINT_OK) return false;
  showLcd("REMOVE FINGER", "WAIT");
  while (fingerprint.getImage() != FINGERPRINT_NOFINGER) delay(80);
  showLcd("SAME FINGER", "PLACE AGAIN");
  started = millis();
  while (millis() - started < 30000 && fingerprint.getImage() != FINGERPRINT_OK) delay(80);
  if (millis() - started >= 30000 || fingerprint.image2Tz(2) != FINGERPRINT_OK ||
      fingerprint.createModel() != FINGERPRINT_OK || fingerprint.storeModel(slot) != FINGERPRINT_OK) return false;
  fingerprintNames.putString(String(slot).c_str(), name.c_str());
  hasTemplates = true;
  return true;
}

bool fingerprintMatch() {
  if (!fingerprintReady || fingerprint.getImage() != FINGERPRINT_OK) return false;
  if (fingerprint.image2Tz() != FINGERPRINT_OK || fingerprint.fingerSearch() != FINGERPRINT_OK) return false;
  activeEmployeeId = "";
  activeEmployeeName = slotName(fingerprint.fingerID);
  if (activeEmployeeName.length() == 0) activeEmployeeName = "Unknown user";
  return true;
}

void monitorFingerprint() {
  static uint32_t cooldownUntil = 0;
  if (millis() < cooldownUntil || !fingerprintReady || !hasTemplates) return;
  if (fingerprintMatch()) {
    cooldownUntil = millis() + 2500;
    if (lockMode == LockMode::LOCKDOWN || !lockController.requestUnlock()) {
      showLcdMomentary("ACCESS DENIED", lockMode == LockMode::LOCKDOWN ? "LOCKDOWN" : "LOCK FAULT");
      queueNewEvent("fingerprint", "Access denied", activeEmployeeId, false);
    } else {
      unlockStartedAt = millis();
      accessEventSent = false;
      showLcdMomentary("ACCESS GRANTED", fitLcdLine(activeEmployeeName));
    }
  }
}

void monitorLock() {
  lockController.update();
  if (lockController.stateChanged()) {
    publishStatus();
    if (lockController.state() == LockState::UNLOCKED && !accessEventSent && activeEmployeeName.length() > 0) {
      queueNewEvent("fingerprint", "Access granted", activeEmployeeId);
      accessEventSent = true;
    }
    if (lockController.state() == LockState::FAULT) {
      queueNewEvent("key_override", lockController.fault(), activeEmployeeId, false);
      showLcdMomentary("LOCK FAULT", "CHECK MECHANISM");
    }
  }
  if (lockController.state() == LockState::UNLOCKED && lockMode == LockMode::NORMAL &&
      millis() - unlockStartedAt >= 5000) {
    lockController.requestLock();
  }
}

void setup() {
  Serial.begin(115200);
  fingerprintSerial.begin(DoorLockConfig::FINGERPRINT_BAUD, SERIAL_8N1,
                          DoorLockConfig::FINGERPRINT_RX_PIN, DoorLockConfig::FINGERPRINT_TX_PIN);
  // Open the GSM UART once at the fixed baud (independently verified
  // reliable); maintainGsm() runs a non-blocking handshake state machine
  // after the power-on settle window passes -- no baud cycling needed.
  gsmSerial.begin(DoorLockConfig::GSM_BAUD, SERIAL_8N1,
                  DoorLockConfig::GSM_RX_PIN, DoorLockConfig::GSM_TX_PIN);
  gsmNotBeforeMs = millis() + DoorLockConfig::GSM_POWER_ON_SETTLE_MS;
  gsmStep = GsmStep::SETTLE;


  lcd.init(); lcd.backlight(); lcdReady = true;
  fingerprint.begin(DoorLockConfig::FINGERPRINT_BAUD);
  fingerprintReady = fingerprint.verifyPassword();
  if (fingerprintReady) {
    fingerprint.getTemplateCount();
    hasTemplates = fingerprint.templateCount > 0;
  }
  fingerprintNames.begin("finger_names", false);
  loadWifiCredentials();
  loadDeviceMode();
  loadSmsPolicy();
  eventQueue.begin();
  if (DoorLockConfig::SERVO_STARTUP_TEST_ENABLED) showLcd("SERVO TEST", "CHECKING...");
  lockController.begin();

  if (strlen(DoorLockConfig::MQTT_CA_CERT) > 0) tlsClient.setCACert(DoorLockConfig::MQTT_CA_CERT);
  else tlsClient.setInsecure();
  // Cap connect/handshake time so a slow or unreachable broker can't freeze
  // the idle-screen marquee for the library's very long defaults (see
  // MQTT_TLS_TIMEOUT_MS comment in door_lock_config.h).
  tlsClient.setConnectionTimeout(DoorLockConfig::MQTT_TLS_TIMEOUT_MS);
  tlsClient.setHandshakeTimeout(DoorLockConfig::MQTT_TLS_TIMEOUT_MS / 1000);
  mqtt.setServer(DoorLockConfig::MQTT_HOST, DoorLockConfig::MQTT_PORT);
  mqtt.setSocketTimeout(DoorLockConfig::MQTT_SOCKET_TIMEOUT_S);
  mqtt.setCallback(mqttCallback);
  lastDisplayedWifiStatus = -1;
  maintainWifi();
  showLcdMomentary("STARTING", lockStateName(lockController.state()));
  Serial.println(F("ESP32 door-lock controller ready."));
}

void loop() {
  maintainLockAndCommunication();
}

void maintainLockAndCommunication() {
  monitorFingerprint();
  monitorLock();
  maintainWifi();
  maintainGsm();
  maintainMqtt();
  updateIdleDisplay();
  if (millis() - lastHeartbeat >= DoorLockConfig::HEARTBEAT_INTERVAL_MS) {
    lastHeartbeat = millis();
    publishStatus();
  }
}