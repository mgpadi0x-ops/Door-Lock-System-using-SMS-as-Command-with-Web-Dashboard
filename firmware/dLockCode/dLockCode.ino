
#include <ArduinoJson.h>
#include <LiquidCrystal_I2C.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Adafruit_Fingerprint.h>
#include <HardwareSerial.h>
#include <time.h>
#include <ESP32Servo.h>

#include "door_lock_config.h"

// ============================================================
// Lock types and state machine
// ============================================================

enum class LockState : uint8_t { UNKNOWN, LOCKED, UNLOCK_REQUESTED, UNLOCKED, LOCK_REQUESTED, FAULT };
enum class LockMode : uint8_t { LOCK, UNLOCK, ADMIN, AUTHORIZED, GUEST };
enum class DeviceWorkflow : uint8_t { IDLE, ENROLLING, COMMAND_PENDING, SYSTEM_ALERT };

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
    case LockMode::LOCK: return "LOCK";
    case LockMode::UNLOCK: return "UNLOCK";
    case LockMode::ADMIN: return "ADMIN";
    case LockMode::GUEST: return "GUEST";
    default: return "AUTHORIZED";
  }
}

bool parseLockMode(const String &value, LockMode &mode) {
  if (value == "LOCK") mode = LockMode::LOCK;
  else if (value == "UNLOCK") mode = LockMode::UNLOCK;
  else if (value == "ADMIN") mode = LockMode::ADMIN;
  else if (value == "AUTHORIZED") mode = LockMode::AUTHORIZED;
  else if (value == "GUEST") mode = LockMode::GUEST;
  else return false;
  return true;
}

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
  void startMove(LockState requestedState, int angle);

  Servo servo_;
  LockState state_ = LockState::UNKNOWN;
  String fault_;
  uint32_t moveStartedAt_ = 0;
  bool changed_ = true;
  uint32_t settledAt_ = 0;
  uint32_t moveDuration_ = 0;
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
  static constexpr uint8_t MAX_EVENTS = 128;
  String key(uint8_t index, const char *suffix) const { return String(index) + suffix; }
  uint8_t findIndex(const String &eventId) const;
  mutable Preferences preferences_;
};

HardwareSerial fingerprintSerial(1);
HardwareSerial gsmSerial(2);
Adafruit_Fingerprint fingerprint(&fingerprintSerial);
LiquidCrystal_I2C lcd(DoorLockConfig::LCD_ADDRESS, DoorLockConfig::LCD_COLUMNS, DoorLockConfig::LCD_ROWS);
Preferences fingerprintNames;
Preferences fingerprintRoles;
Preferences fingerprintIds;
Preferences fingerprintActive;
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
bool enrollmentInProgress = false;
uint32_t lastFingerprintProbeAt = 0;
LockMode lockMode = LockMode::AUTHORIZED;
String gsmLine;
String activeEmployeeId;
String activeEmployeeName;
String enrollmentEmployeeId;
String enrollmentName;
String enrollmentRole;
String enrollmentPhone;
String lastEnrollmentName;
String lastEnrollmentRole;
String lastEnrollmentPhone;
bool accessEventSent = false;
DeviceWorkflow deviceWorkflow = DeviceWorkflow::IDLE;
String deviceWorkflowDetail;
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
enum class GsmStep : uint8_t { SETTLE, SEND_AT, WAIT_AT, SEND_CPIN, WAIT_CPIN, SEND_CMGF, WAIT_CMGF, SEND_CNMI, WAIT_CNMI, READY, RETRY_WAIT };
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
bool authorizedSlots[128] = {};
uint32_t guestUntilMillis = 0;
time_t guestUntilEpoch = 0;
bool guestScheduleActive = false;
time_t guestStartEpoch = 0;
time_t guestEndEpoch = 0;
uint16_t lastEnrollmentSlot = 0;
uint16_t lastEnrollmentSlots[3] = {};
uint8_t lastEnrollmentSlotCount = 0;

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
void showProductionNotice(const String &line1, const String &line2 = "", bool persistent = false);
void resumeIdleDisplay();
void collectIdleStatusMessages(String messages[], uint8_t &count);
void updateIdleDisplay();
void handleSms(const String &sender, String command);
void maintainWifi();
void maintainGsm();
void maintainMqtt();
void monitorLock();

bool isAuthorizedSmsSender(const String &sender) {
  // The dashboard defines an empty policy as unrestricted SMS access until
  // administrators have supplied a phone-number allowlist.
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
  // Explicitly allocate all four LEDC timers up front, matching the official
  // ESP32Servo "Sweep" example. Without this, attach() can silently fail on
  // some ESP32 Arduino core 3.x builds (no servo movement, no error) if the
  // PWM timer pool gets left in an inconsistent auto-allocation state. The
  // PWM signal pin is attached once here and stays attached permanently.
  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  ESP32PWM::allocateTimer(2);
  ESP32PWM::allocateTimer(3);
  servo_.setPeriodHertz(50);
  const int channel = servo_.attach(DoorLockConfig::SERVO_PIN);
  if (!servo_.attached()) {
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
    runStartupServoTest();
  } else {
    servo_.write(DoorLockConfig::SERVO_LOCKED_ANGLE);
  }

  state_ = LockState::LOCKED;
  settledAt_ = millis();
  changed_ = true;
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

void LockController::update() {
  const uint32_t now = millis();
  if ((state_ == LockState::LOCK_REQUESTED || state_ == LockState::UNLOCK_REQUESTED) &&
      now - moveStartedAt_ >= moveDuration_) {
    state_ = state_ == LockState::LOCK_REQUESTED ? LockState::LOCKED : LockState::UNLOCKED;
    fault_ = "";
    settledAt_ = now;
    changed_ = true;
  }
}

void LockController::startMove(LockState requestedState, int angle) {
  servo_.write(angle);
  state_ = requestedState;
  moveStartedAt_ = millis();
  moveDuration_ = requestedState == LockState::LOCK_REQUESTED
                    ? DoorLockConfig::LOCK_MOVE_TIME_MS
                    : DoorLockConfig::UNLOCK_MOVE_TIME_MS;
  changed_ = true;
}

bool LockController::requestUnlock() {
  if (state_ == LockState::UNLOCKED || state_ == LockState::UNLOCK_REQUESTED) return true;
  if (state_ != LockState::LOCKED) return false;
  fault_ = "";
  startMove(LockState::UNLOCK_REQUESTED, DoorLockConfig::SERVO_UNLOCKED_ANGLE);
  return true;
}

bool LockController::requestLock() {
  if (state_ == LockState::LOCKED || state_ == LockState::LOCK_REQUESTED) return true;
  if (state_ != LockState::UNLOCKED) return false;
  fault_ = "";
  startMove(LockState::LOCK_REQUESTED, DoorLockConfig::SERVO_LOCKED_ANGLE);
  return true;
}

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
  const String savedMode = devicePreferences.getString("mode", "AUTHORIZED");
  LockMode restoredMode;
  if (!parseLockMode(savedMode, restoredMode)) {
    lockMode = LockMode::AUTHORIZED;
    saveDeviceMode(lockMode);
    return;
  }
  if (isPersistentAccessMode(restoredMode)) {
    lockMode = restoredMode;
  } else {
    lockMode = LockMode::AUTHORIZED;
    saveDeviceMode(lockMode);
  }
}

void saveDeviceMode(LockMode mode) {
  devicePreferences.putString("mode", lockModeName(mode));
}

bool isPersistentAccessMode(LockMode mode) {
  return mode == LockMode::ADMIN || mode == LockMode::AUTHORIZED || mode == LockMode::GUEST;
}

bool isImmediateActionMode(LockMode mode) {
  return mode == LockMode::LOCK || mode == LockMode::UNLOCK;
}

String slotRole(uint16_t slot) { return fingerprintRoles.getString(String(slot).c_str(), "AUTHORIZED"); }
String slotEmployeeId(uint16_t slot) { return fingerprintIds.getString(String(slot).c_str(), ""); }
bool slotIsActive(uint16_t slot) { return fingerprintActive.getBool(String(slot).c_str(), true); }
uint16_t adminSlot() { return devicePreferences.getUShort("admin_slot", 0); }

void setAdminSlot(uint16_t slot) { devicePreferences.putUShort("admin_slot", slot); }

bool isAdminSlot(uint16_t slot) {
  for (uint8_t index = 0; index < 3; index++) {
    if (devicePreferences.getUShort((String("admin_slot_") + index).c_str(), 0) == slot) return true;
  }
  return slot == adminSlot();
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
bool smsSendActive = false;
uint8_t smsSendStep = 0;
String smsSendPhone;
String smsSendMessage;
String smsSendResponse;
uint32_t smsSendDeadline = 0;

void pumpGsmSerial() {
  while (gsmSerial.available()) {
    const char character = (char)gsmSerial.read();
    gsmPendingResponse += character;
    if (character == '\n') {
      gsmLine.trim();
      if (DoorLockConfig::GSM_DEBUG_ENABLED && gsmLine.length() > 0) {
        Serial.print(F("GSM < "));
        Serial.println(gsmLine);
      }
      if (gsmLine.startsWith("+CMT:")) {
        const int first = gsmLine.indexOf('"');
        const int second = gsmLine.indexOf('"', first + 1);
        gsmSmsSender = (first >= 0 && second > first) ? gsmLine.substring(first + 1, second) : "";
        gsmAwaitingSmsBody = true;
      } else if (gsmAwaitingSmsBody && gsmLine.length() > 0) {
        Serial.print(F("SMS received from "));
        Serial.print(gsmSmsSender);
        Serial.print(F(": "));
        Serial.println(gsmLine);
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
  if (DoorLockConfig::GSM_DEBUG_ENABLED) {
    Serial.print(F("GSM > "));
    Serial.println(command);
  }
  gsmSerial.println(command);
  gsmStepDeadline = millis() + DoorLockConfig::GSM_COMMAND_TIMEOUT_MS;
}

void sendSms(const String &phone, const String &message) {
  if (!gsmReady || phone.length() == 0 || smsSendActive) return;
  smsSendPhone = phone;
  smsSendMessage = message;
  gsmPendingResponse = "";
  smsSendResponse = "";
  smsSendActive = true;
  smsSendStep = 0;
  smsSendDeadline = millis();
}

void maintainSmsSend() {
  if (!smsSendActive) return;
  const uint32_t now = millis();
  if (smsSendStep == 0) {
    Serial.print(F("GSM > AT+CMGS to "));
    Serial.println(smsSendPhone);
    gsmPendingResponse = "";
    gsmSerial.print(F("AT+CMGS=\""));
    gsmSerial.print(smsSendPhone);
    gsmSerial.println(F("\""));
    smsSendStep = 1;
    smsSendDeadline = now + 3000;
    return;
  }
  if (smsSendStep == 1 && (gsmPendingResponse.indexOf(">") >= 0 || now >= smsSendDeadline)) {
    if (gsmPendingResponse.indexOf(">") < 0) {
      Serial.println(F("GSM: SMS send failed; no CMGS prompt."));
      smsSendActive = false;
      return;
    }
    gsmPendingResponse = "";
    gsmSerial.print(smsSendMessage);
    gsmSerial.write(26);
    smsSendStep = 2;
    smsSendResponse = "";
    smsSendDeadline = now + 10000;
    return;
  }
  if (smsSendStep == 2) {
    smsSendResponse = gsmPendingResponse;
    if (smsSendResponse.indexOf("OK") >= 0 || smsSendResponse.indexOf("ERROR") >= 0 || now >= smsSendDeadline) {
      if (smsSendResponse.indexOf("OK") >= 0) {
        Serial.println(F("GSM: SMS reply sent."));
      } else {
        Serial.print(F("GSM: SMS reply failed: "));
        Serial.println(smsSendResponse);
      }
      smsSendActive = false;
      smsSendStep = 0;
    }
  }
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


/// -------------COMMANDS---------------------//////
String eventPayload(const String &eventId, const char *eventType, const String &detail,
                    const String &employeeId = "", bool success = true);

void handleSms(const String &sender, String command) {
  command.trim();
  showLcdMomentary("SMS RECEIVED", fitLcdLine(command));
  String normalized = command;
  normalized.toUpperCase();
  if (!isAuthorizedSmsSender(sender)) {
    Serial.println(F("SMS rejected: sender is not authorized."));
    queueSmsEvent(sender, command, false, "Sender is not assigned in dashboard");
    return;
  }
  if (normalized.startsWith("ENROLL ")) {
    String details = command.substring(7);
    details.trim();
    const int separator = details.lastIndexOf(' ');
    String role = separator > 0 ? details.substring(separator + 1) : "";
    String name = separator > 0 ? details.substring(0, separator) : "";
    role.trim(); role.toUpperCase();
    name.trim();
    if ((role != "AUTHORIZED" && role != "ADMIN") || name.length() == 0 || name.length() > 40) {
      showProductionNotice("BAD ENROLL CMD", "USE: ENROLL Name ROLE");
      queueSmsEvent(sender, command, false, "Invalid enrollment format");
    } else {
      if (!ensureFingerprintReady()) {
        showProductionNotice("ENROLLMENT FAILED", "SENSOR NOT READY");
        const String employeeId = newId("employee");
        const String eventId = newId("enroll");
        queueEvent(eventPayload(eventId, "enrollment_failed",
                  "Fingerprint sensor not ready or not responding", employeeId, false), eventId);
        queueSmsEvent(sender, command, false, "Fingerprint sensor not ready");
        publishStatus();
        return;
      }
      uint16_t slot = 0;
      const String employeeId = newId("employee");
      const bool success = enrollFingerprint(name, role, employeeId, slot);
      showLcdMomentary(success ? "ENROLLMENT OK" : "ENROLLMENT FAILED", success ? name : "CHECK SENSOR");
      const String eventId = newId("enroll");
      queueEvent(eventPayload(eventId, success ? "enrollment_success" : "enrollment_failed",
              success ? "Fingerprint enrolled" : "Fingerprint enrollment failed",
              employeeId, success), eventId);
      queueSmsEvent(sender, command, success, success ? "Fingerprint enrollment accepted" : "Fingerprint enrollment failed");
      publishStatus();
    }
  } else if (normalized.startsWith("SETWIFI ")) {
    const int divider = command.indexOf('|');
    const String ssid = divider > 8 ? command.substring(8, divider) : "";
    const String password = divider > 8 ? command.substring(divider + 1) : "";
    const bool accepted = divider > 8 && saveWifiCredentials(ssid, password);
    showLcdMomentary(accepted ? "WIFI SAVED" : "INVALID WIFI", accepted ? "NETWORK UPDATED" : "CHECK SSID/PASS");
    queueSmsEvent(sender, command, accepted, accepted ? "Wi-Fi settings saved" : "Invalid Wi-Fi settings");
  } else if (normalized == "LOCK") {
    const bool accepted = lockController.requestLock();
    showLcdMomentary(accepted ? "LOCK REQUESTED" : "LOCK NOT READY", accepted ? "WAITING TO LOCK" : "CHECK MOTOR");
    queueSmsEvent(sender, command, accepted, accepted ? "Lock requested" : "Invalid physical state");
  } else if (normalized == "UNLOCK") {
    const bool accepted = lockController.requestUnlock();
    unlockStartedAt = millis();
    showLcdMomentary(accepted ? "UNLOCK REQUESTED" : "UNLOCK NOT READY", accepted ? "WAITING TO OPEN" : "CHECK MOTOR");
    queueSmsEvent(sender, command, accepted, accepted ? "Unlock requested" : "Invalid physical state");
  } else {
    showLcdMomentary("INVALID CMD", "ENROLL/LOCK/UNLOCK");
    queueSmsEvent(sender, command, false, "Unsupported command");
  }
}

/// ^^^^^^^^^^^^^-------------COMMANDS---------------------^^^^^^^^^^^^^^^^^^//////

// GSM (SIM900A) setup retries command configuration when the module has not
// yet completed the same text-mode and direct-delivery initialization used by
// the working standalone receiver sketch.
void maintainGsm() {
  const uint32_t now = millis();

  // Always drain whatever bytes are waiting, regardless of step, so
  // incoming SMS pushes are never lost even mid-setup.
  pumpGsmSerial();
  maintainSmsSend();

  switch (gsmStep) {
    case GsmStep::SETTLE:
      if (now < gsmNotBeforeMs) return;
      gsmStep = GsmStep::SEND_AT;
      return;

    case GsmStep::SEND_AT:
      sendGsmCommandAsync("AT");
      gsmStep = GsmStep::WAIT_AT;
      return;
    case GsmStep::WAIT_AT:
      if (gsmPendingResponse.indexOf("OK") >= 0) { gsmStep = GsmStep::SEND_CPIN; return; }
      if (now >= gsmStepDeadline) {
        Serial.println(F("GSM: no response to AT. Check power, TX/RX pins, and baud rate."));
        showProductionNotice("GSM OFFLINE", "NO AT RESPONSE");
        gsmStep = GsmStep::RETRY_WAIT;
      }
      return;

    case GsmStep::SEND_CPIN:
      sendGsmCommandAsync("AT+CPIN?");
      gsmStep = GsmStep::WAIT_CPIN;
      return;
    case GsmStep::WAIT_CPIN:
      if (gsmPendingResponse.indexOf("+CPIN: READY") >= 0) {
        gsmStep = GsmStep::SEND_CMGF;
        return;
      }
      if (now >= gsmStepDeadline) {
        Serial.print(F("GSM: SIM is missing, locked, or not ready: "));
        Serial.println(gsmPendingResponse);
        showProductionNotice("SMS UNAVAILABLE", "CHECK SIM CARD");
        gsmStep = GsmStep::RETRY_WAIT;
      }
      return;

    case GsmStep::SEND_CMGF:
      sendGsmCommandAsync("AT+CMGF=1");
      gsmStep = GsmStep::WAIT_CMGF;
      return;
    case GsmStep::WAIT_CMGF:
      if (gsmPendingResponse.indexOf("OK") >= 0) { gsmStep = GsmStep::SEND_CNMI; return; }
      if (now >= gsmStepDeadline) {
        Serial.print(F("GSM: AT+CMGF=1 failed: "));
        Serial.println(gsmPendingResponse);
        showProductionNotice("GSM ERROR", "CMGF FAILED");
        gsmStep = GsmStep::RETRY_WAIT;
      }
      return;

    case GsmStep::SEND_CNMI:
      sendGsmCommandAsync("AT+CNMI=2,2,0,0,0");
      gsmStep = GsmStep::WAIT_CNMI;
      return;
    case GsmStep::WAIT_CNMI:
      if (gsmPendingResponse.indexOf("OK") >= 0) {
        gsmReady = true;
        Serial.println(F("GSM ready: SMS reception enabled."));
        showProductionNotice("GSM READY", "SMS ENABLED");
        gsmStep = GsmStep::READY;
        return;
      }
      if (now >= gsmStepDeadline) {
        Serial.print(F("GSM: AT+CNMI failed: "));
        Serial.println(gsmPendingResponse);
        showProductionNotice("GSM ERROR", "CNMI FAILED");
        gsmStep = GsmStep::RETRY_WAIT;
      }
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
  transientShownAt = 0;
  renderLcd(line1, line2);
}

// Displays a message for a short hold time, then automatically returns to
// the idle marquee/status screen. Used for transient status updates (Wi-Fi
// state changes, access results, faults) so the idle screen isn't stuck off.
void showLcdMomentary(const String &line1, const String &line2) {
  if (deviceWorkflow != DeviceWorkflow::IDLE && deviceWorkflow != DeviceWorkflow::ENROLLING) return;
  lcdIdleActive = false;
  transientShownAt = millis();
  renderLcd(line1, line2);
}

void setDeviceWorkflow(DeviceWorkflow workflow, const String &line1 = "", const String &line2 = "") {
  deviceWorkflow = workflow;
  deviceWorkflowDetail = line2;
  if (workflow == DeviceWorkflow::IDLE) {
    lcdIdleActive = true;
    transientShownAt = 0;
    resumeIdleDisplay();
    return;
  }
  lcdIdleActive = false;
  transientShownAt = 0;
  renderLcd(line1, line2);
}

void clearDeviceWorkflow() {
  setDeviceWorkflow(DeviceWorkflow::IDLE);
}

void showProductionNotice(const String &line1, const String &line2, bool persistent) {
  Serial.print(F("PROD: "));
  Serial.print(line1);
  if (line2.length() > 0) {
    Serial.print(F(" | "));
    Serial.println(line2);
  } else {
    Serial.println();
  }
  if (persistent) {
    if (deviceWorkflow == DeviceWorkflow::ENROLLING || deviceWorkflow == DeviceWorkflow::COMMAND_PENDING) {
      setDeviceWorkflow(DeviceWorkflow::ENROLLING, line1, line2);
    } else {
      setDeviceWorkflow(DeviceWorkflow::SYSTEM_ALERT, line1, line2);
    }
  } else {
    showLcdMomentary(line1, line2);
  }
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
  if (!fingerprintReady) {
    messages[count++] = "FINGERPRINT OFF";
  }
  if (lockController.state() == LockState::FAULT) {
    messages[count++] = "LOCK FAULT";
  }
  if (lockMode == LockMode::LOCK) {
    messages[count++] = "LOCK MODE";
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

  if (deviceWorkflow != DeviceWorkflow::IDLE) return;

  // A transient message (showLcdMomentary) holds the screen briefly before
  // the idle screen takes back over. Persistent messages from showLcd() are
  // intentionally left alone until another explicit LCD update replaces them.
  if (!lcdIdleActive) {
    if (transientShownAt == 0) return;
    if (millis() - transientShownAt < DoorLockConfig::LCD_TRANSIENT_HOLD_MS) return;
    transientShownAt = 0;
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

String iso8601UtcFromEpoch(time_t epoch) {
  if (epoch <= 0) return "";
  char buffer[32];
  struct tm *timeinfo = gmtime(&epoch);
  if (timeinfo == nullptr) return "";
  strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", timeinfo);
  return String(buffer);
}

time_t parseIso8601Utc(const String &value) {
  if (value.length() < 20) return 0;
  char buffer[32];
  value.toCharArray(buffer, sizeof(buffer));
  struct tm parsed = {};
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  if (sscanf(buffer, "%4d-%2d-%2dT%2d:%2d:%2dZ", &year, &month, &day, &hour, &minute, &second) != 7) {
    return 0;
  }
  if (month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 ||
      minute < 0 || minute > 59 || second < 0 || second > 59) {
    return 0;
  }
  parsed.tm_year = year - 1900;
  parsed.tm_mon = month - 1;
  parsed.tm_mday = day;
  parsed.tm_hour = hour;
  parsed.tm_min = minute;
  parsed.tm_sec = second;
  parsed.tm_isdst = 0;
  return mktime(&parsed);
}

String newId(const char *prefix) {
  return String(prefix) + "-" + String(millis(), HEX) + "-" + String((uint32_t)esp_random(), HEX);
}

String eventPayload(const String &eventId, const char *eventType, const String &detail,
                    const String &employeeId, bool success) {
  StaticJsonDocument<512> document;
  document["event_id"] = eventId;
  document["event_type"] = eventType;
  document["device_id"] = DoorLockConfig::DEVICE_ID;
  document["detail"] = detail;
  document["success"] = success;
  document["source"] = "device";
  document["actor_type"] = employeeId.length() > 0 ? "employee" : "device";
  document["actor_id"] = employeeId.length() > 0 ? employeeId : DoorLockConfig::DEVICE_ID;
  document["actor_phone"] = "";
  document["lock_state"] = lockStateName(lockController.state());
  document["mode"] = lockModeName(lockMode);
  document["device_timestamp"] = String(millis());
  if (employeeId.length() > 0) document["employee_id"] = employeeId;
  if (String(eventType).startsWith("enrollment_")) {
    document["name"] = lastEnrollmentName;
    document["role"] = lastEnrollmentRole;
    if (lastEnrollmentPhone.length() > 0) document["phone"] = lastEnrollmentPhone;
    document["fingerprint_slot"] = lastEnrollmentSlot;
    JsonArray enrollmentSlots = document.createNestedArray("fingerprint_slots");
    for (uint8_t index = 0; index < lastEnrollmentSlotCount; index++) enrollmentSlots.add(lastEnrollmentSlots[index]);
  }
  String output;
  serializeJson(document, output);
  return output;
}

bool publishEventPayload(const String &eventId, const String &payload) {
  if (!mqtt.connected()) return false;
  const String topic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/events";
  if (!mqtt.publish(topic.c_str(), payload.c_str(), false)) {
    return false;
  }
  lastHeartbeat = millis();
  Serial.print(F("MQTT event published live: "));
  Serial.println(eventId);
  return true;
}

void queueEvent(const String &payload, const String &eventId) {
  if (mqtt.connected()) {
    if (publishEventPayload(eventId, payload)) {
      return;
    }
    Serial.print(F("MQTT live publish failed; queueing event: "));
    Serial.println(eventId);
  }

  if (!eventQueue.enqueue(eventId, payload)) {
    showLcdMomentary("EVENT QUEUE FULL", "CHECK MQTT");
    Serial.println(F("Event queue full; event was not persisted."));
    return;
  }

  Serial.print(F("Event queued for retry: "));
  Serial.println(eventId);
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
  document["admin_slot"] = adminSlot();
  JsonArray slots = document.createNestedArray("authorized_slots");
  for (uint16_t slot = 1; slot < 128; slot++) {
    if (authorizedSlots[slot]) slots.add(slot);
  }
  if (lockMode == LockMode::GUEST) {
    if (guestUntilEpoch > 0) {
      document["guest_until"] = iso8601UtcFromEpoch(guestUntilEpoch);
      document["guest_remaining_seconds"] = (guestUntilEpoch > time(nullptr)) ? (guestUntilEpoch - time(nullptr)) : 0;
    } else if (guestUntilMillis > 0) {
      const uint32_t remaining = (guestUntilMillis > millis()) ? (guestUntilMillis - millis()) / 1000 : 0;
      document["guest_remaining_seconds"] = remaining;
      document["guest_until"] = iso8601UtcFromEpoch(time(nullptr) + remaining);
    }
    if (guestScheduleActive) {
      JsonArray schedule = document.createNestedArray("schedule");
      JsonObject window = schedule.createNestedObject();
      window["start"] = iso8601UtcFromEpoch(guestStartEpoch);
      window["end"] = iso8601UtcFromEpoch(guestEndEpoch);
      document["guest_start_epoch"] = (long)guestStartEpoch;
      document["guest_end_epoch"] = (long)guestEndEpoch;
    }
  }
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

  while (true) {
    String eventId;
    String payload;
    if (!eventQueue.peek(eventId, payload)) {
      break;
    }

    const String topic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/events";
    if (!mqtt.publish(topic.c_str(), payload.c_str(), false)) {
      break;
    }

    lastHeartbeat = millis();
    if (eventQueue.acknowledge(eventId)) {
      Serial.print(F("MQTT queued event published and removed: "));
      Serial.println(eventId);
    } else {
      Serial.print(F("MQTT queued event published but queue removal failed: "));
      Serial.println(eventId);
    }
  }
}

void mqttCallback(char *topic, byte *message, unsigned int length) {
  String body;
  body.reserve(length + 1);
  for (unsigned int index = 0; index < length; index++) body += (char)message[index];

  const String ackPrefix = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/ack/";
  if (String(topic).startsWith(ackPrefix)) {
    const String ackEventId = String(topic).substring(ackPrefix.length());
    if (ackEventId.length() > 0) {
      const bool removed = eventQueue.acknowledge(ackEventId);
      if (removed) {
        Serial.print(F("MQTT ACK consumed: "));
        Serial.println(ackEventId);
      }
    }
    publishStatus();
    return;
  }

  StaticJsonDocument<512> document;
  if (deserializeJson(document, body) != DeserializationError::Ok) return;
  const char *type = document["type"] | "";
  const String commandId = document["command_id"] | "";
  const bool isEnrollmentCommand = strcmp(type, "REGISTER") == 0 || strcmp(type, "ENROLL") == 0;
  auto acknowledgeCommand = [&](bool success, const String &reason) {
    if (commandId.length() == 0) return;
    const String actorId = document["issued_by"] | document["requested_by"] | document["employee_id"] | document["actor_id"] | "";
    const String actorPhone = document["actor_phone"] | document["phone"] | "";
    StaticJsonDocument<256> ack;
    ack["event_id"] = newId("command");
    ack["event_type"] = success ? "command_applied" : "command_failed";
    ack["command_id"] = commandId;
    ack["success"] = success;
    ack["reason"] = reason;
    ack["device_id"] = DoorLockConfig::DEVICE_ID;
    ack["source"] = "device";
    ack["actor_type"] = actorId.length() > 0 ? "admin" : "device";
    ack["actor_id"] = actorId.length() > 0 ? actorId : DoorLockConfig::DEVICE_ID;
    ack["actor_phone"] = actorPhone;
    ack["admin_phone"] = actorPhone;
    String payload;
    serializeJson(ack, payload);
    queueEvent(payload, ack["event_id"].as<String>());
  };
  if (enrollmentInProgress && !isEnrollmentCommand) {
    if (commandId.length() > 0) {
      StaticJsonDocument<256> ack;
      ack["event_id"] = newId("command");
      ack["event_type"] = "command_failed";
      ack["command_id"] = commandId;
      ack["success"] = false;
      ack["reason"] = "Enrollment in progress; wait for enrollment result";
      ack["device_id"] = DoorLockConfig::DEVICE_ID;
      String payload;
      serializeJson(ack, payload);
      queueEvent(payload, ack["event_id"].as<String>());
    }
    return;
  }
  if (enrollmentInProgress && isEnrollmentCommand) {
    acknowledgeCommand(false, "Another enrollment is already in progress");
    return;
  }
  if (strcmp(type, "SMS_POLICY") == 0) {
    smsPolicyCount = 0;
    for (JsonVariant phone : document["phones"].as<JsonArray>()) {
      if (smsPolicyCount >= 8) break;
      const String value = phone.as<String>();
      if (value.length() > 0) smsPolicyPhones[smsPolicyCount++] = value;
    }
    saveSmsPolicy();
  } else if (strcmp(type, "STATUS_REQUEST") == 0) {
    clearDeviceWorkflow();
    publishStatus();
  } else if (strcmp(type, "DELETE_USER") == 0) {
    const uint16_t slot = document["fingerprint_slot"] | 0;
    bool success = slot > 0 && fingerprintReady;
    JsonArray slots = document["fingerprint_slots"].as<JsonArray>();
    if (slots.isNull()) {
      success = success && fingerprint.deleteModel(slot) == FINGERPRINT_OK;
    } else {
      for (JsonVariant value : slots) {
        const uint16_t deleteSlot = value.as<uint16_t>();
        if (deleteSlot > 0 && fingerprint.deleteModel(deleteSlot) != FINGERPRINT_OK) success = false;
      }
    }
    if (success) {
      if (slots.isNull()) {
        fingerprintNames.remove(String(slot).c_str());
        fingerprintRoles.remove(String(slot).c_str());
        fingerprintIds.remove(String(slot).c_str());
        fingerprintActive.remove(String(slot).c_str());
        authorizedSlots[slot] = false;
      } else {
        for (JsonVariant value : slots) {
          const uint16_t deleteSlot = value.as<uint16_t>();
          fingerprintNames.remove(String(deleteSlot).c_str());
          fingerprintRoles.remove(String(deleteSlot).c_str());
          fingerprintIds.remove(String(deleteSlot).c_str());
          fingerprintActive.remove(String(deleteSlot).c_str());
          authorizedSlots[deleteSlot] = false;
        }
      }
      fingerprint.getTemplateCount();
      hasTemplates = fingerprint.templateCount > 0;
    }
    acknowledgeCommand(success, success ? "Fingerprint deleted" : "Fingerprint deletion failed");
    publishStatus();
  } else if (strcmp(type, "UPDATE_USER") == 0) {
    const uint16_t slot = document["fingerprint_slot"] | 0;
    const String updatedName = document["name"] | "Unknown";
    const String updatedRole = document["role"] | "AUTHORIZED";
    const String updatedId = document["employee_id"] | "";
    bool success = slot > 0 && slot < 128;
    JsonArray updateSlots = document["fingerprint_slots"].as<JsonArray>();
    if (updateSlots.isNull()) {
      success = success && fingerprintNames.putString(String(slot).c_str(), updatedName.c_str()) > 0;
    } else {
      for (JsonVariant value : updateSlots) {
        const uint16_t updateSlot = value.as<uint16_t>();
        if (updateSlot == 0 || updateSlot >= 128 || fingerprintNames.putString(String(updateSlot).c_str(), updatedName.c_str()) == 0) success = false;
      }
    }
    if (success) {
      if (updateSlots.isNull()) {
        fingerprintRoles.putString(String(slot).c_str(), updatedRole.c_str());
        fingerprintIds.putString(String(slot).c_str(), updatedId.c_str());
        fingerprintActive.putBool(String(slot).c_str(), document["active"] | true);
        authorizedSlots[slot] = (document["active"] | true);
      } else {
        for (JsonVariant value : updateSlots) {
          const uint16_t updateSlot = value.as<uint16_t>();
          fingerprintRoles.putString(String(updateSlot).c_str(), updatedRole.c_str());
          fingerprintIds.putString(String(updateSlot).c_str(), updatedId.c_str());
          fingerprintActive.putBool(String(updateSlot).c_str(), document["active"] | true);
          authorizedSlots[updateSlot] = (document["active"] | true);
        }
      }
    }
    acknowledgeCommand(success, success ? "User updated" : "User update failed");
    publishStatus();
  } else if (strcmp(type, "ACCESS_POLICY") == 0) {
    String mode = document["mode"] | "AUTHORIZED";
    LockMode requestedMode;
    const bool validMode = parseLockMode(mode, requestedMode);
    if (validMode && isPersistentAccessMode(requestedMode)) {
      for (uint16_t slot = 0; slot < 128; slot++) authorizedSlots[slot] = false;
      if (!document["allowed_slots"].isNull()) {
        for (JsonVariant value : document["allowed_slots"].as<JsonArray>()) {
          const uint16_t slot = value.as<uint16_t>();
          if (slot > 0 && slot < 128) authorizedSlots[slot] = true;
        }
      }
      lockMode = requestedMode;
      saveDeviceMode(lockMode);
      guestUntilMillis = 0;
      guestUntilEpoch = 0;
      guestScheduleActive = false;
      guestStartEpoch = 0;
      guestEndEpoch = 0;
      if (requestedMode == LockMode::GUEST) {
        const uint32_t minutes = document["minutes"] | 0;
        if (minutes > 0) {
          guestUntilMillis = millis() + (uint32_t)minutes * 60000UL;
          guestUntilEpoch = time(nullptr) + (time_t)minutes * 60;
        }
        JsonArray schedule = document["schedule"].as<JsonArray>();
        if (!schedule.isNull() && schedule.size() > 0) {
          const String startIso = schedule[0]["start"] | "";
          const String endIso = schedule[0]["end"] | "";
          if (startIso.length() > 0 && endIso.length() > 0) {
            const time_t startEpoch = parseIso8601Utc(startIso);
            const time_t endEpoch = parseIso8601Utc(endIso);
            if (startEpoch > 0) guestStartEpoch = startEpoch;
            if (endEpoch > 0) guestEndEpoch = endEpoch;
          }
        }
        if (document["schedule_start_epoch"].isNull() == false) {
          guestStartEpoch = document["schedule_start_epoch"] | 0;
        }
        if (document["schedule_end_epoch"].isNull() == false) {
          guestEndEpoch = document["schedule_end_epoch"] | 0;
        }
        guestScheduleActive = guestStartEpoch > 0 && guestEndEpoch > guestStartEpoch;
        if (!guestScheduleActive || time(nullptr) >= guestStartEpoch) lockController.requestUnlock();
      }
      acknowledgeCommand(true, "Access policy applied");
      publishStatus();
    } else acknowledgeCommand(false, "Invalid or non-persistent mode");
  } else if (strcmp(type, "REGISTER") == 0 || strcmp(type, "ENROLL") == 0) {
    enrollmentInProgress = true;
    setDeviceWorkflow(DeviceWorkflow::ENROLLING, "ENROLL", "STARTING...");
    enrollmentEmployeeId = document["employee_id"] | document["emp_id"] | newId("employee");
    enrollmentName = document["name"] | "Unknown";
    enrollmentRole = document["role"] | "AUTHORIZED";
    enrollmentPhone = document["phone"] | "";
    lastEnrollmentName = enrollmentName;
    lastEnrollmentRole = enrollmentRole;
    lastEnrollmentPhone = enrollmentPhone;
    const String name = enrollmentName;
    const String role = enrollmentRole;
    const String employeeId = enrollmentEmployeeId;
    uint16_t slot = 0;
    const bool success = enrollFingerprint(name, role, employeeId, slot);
    enrollmentInProgress = false;
    if (success) {
      setDeviceWorkflow(DeviceWorkflow::COMMAND_PENDING, "ENROLLMENT OK", name);
    } else {
      setDeviceWorkflow(DeviceWorkflow::SYSTEM_ALERT, "ENROLLMENT FAILED", "CHECK SENSOR");
    }
    queueNewEvent(success ? "enrollment_success" : "enrollment_failed",
                  success ? "Fingerprint enrolled" : "Fingerprint enrollment failed", employeeId, success);
    acknowledgeCommand(success, success ? "Enrollment complete" : "Enrollment failed");
    publishStatus();
    clearDeviceWorkflow();
  } else if (strcmp(type, "MODE") == 0 || strcmp(type, "SET_MODE") == 0) {
    LockMode requestedMode;
    String mode = document["mode"] | "AUTHORIZED";
    if (parseLockMode(mode, requestedMode)) {
      if (isPersistentAccessMode(requestedMode)) {
        lockMode = requestedMode;
        saveDeviceMode(lockMode);
      } else if (isImmediateActionMode(requestedMode)) {
        if (requestedMode == LockMode::LOCK) {
          lockController.requestLock();
        } else if (requestedMode == LockMode::UNLOCK) {
          activeEmployeeId = document["employee_id"] | "";
          activeEmployeeName = document["issued_by"] | "dashboard";
          unlockStartedAt = millis();
          lockController.requestUnlock();
        }
      }
      acknowledgeCommand(true, "Command accepted");
      publishStatus();
      queueNewEvent("dashboard_command", "Mode changed to " + mode);
    } else acknowledgeCommand(false, "Invalid mode");
  } else if (strcmp(type, "LOCK") == 0) {
    setDeviceWorkflow(DeviceWorkflow::COMMAND_PENDING, "LOCK", "REQUESTED");
    const bool success = lockController.requestLock();
    if (success) {
      showLcdMomentary("LOCK REQUESTED", "WAITING...");
    }
    acknowledgeCommand(success, success ? "Lock requested" : "Lock unavailable");
    clearDeviceWorkflow();
  } else if (strcmp(type, "UNLOCK") == 0) {
    setDeviceWorkflow(DeviceWorkflow::COMMAND_PENDING, "UNLOCK", "REQUESTED");
    activeEmployeeId = document["employee_id"] | "";
    activeEmployeeName = document["issued_by"] | "dashboard";
    unlockStartedAt = millis();
    const bool success = lockController.requestUnlock();
    if (success) {
      showLcdMomentary("UNLOCK REQUESTED", "WAITING...");
    }
    acknowledgeCommand(success, success ? "Unlock requested" : "Unlock unavailable");
    clearDeviceWorkflow();
  }
}

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (strlen(DoorLockConfig::MQTT_HOST) == 0) {
    Serial.println(F("MQTT: host is empty."));
    return;
  }
  if (mqtt.connected()) {
    mqtt.loop();
    publishQueuedEvents();
    return;
  }
  if (millis() - lastMqttAttempt < DoorLockConfig::MQTT_RETRY_INTERVAL_MS) return;
  lastMqttAttempt = millis();
  const String commandTopic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/commands";
  const String ackTopic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/ack/+";
  Serial.print(F("MQTT: connecting to "));
  Serial.print(DoorLockConfig::MQTT_HOST);
  Serial.print(F(":"));
  Serial.println(DoorLockConfig::MQTT_PORT);
  if (mqtt.connect((String("door-lock-") + DoorLockConfig::DEVICE_ID).c_str(), DoorLockConfig::MQTT_USERNAME,
                  DoorLockConfig::MQTT_PASSWORD)) {
    mqtt.subscribe(commandTopic.c_str(), 1);
    mqtt.subscribe(ackTopic.c_str(), 1);
    Serial.println(F("MQTT: connected."));
    publishStatus();
  } else {
    Serial.print(F("MQTT: connect failed, state="));
    Serial.println(mqtt.state());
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

bool ensureFingerprintReady() {
  if (fingerprintReady) return true;
  deviceWorkflow = DeviceWorkflow::ENROLLING;
  fingerprintReady = fingerprint.verifyPassword();
  if (!fingerprintReady) {
    Serial.println(F("Fingerprint probe failed during enrollment setup."));
    showProductionNotice("FINGERPRINT OFF", "SENSOR NOT READY");
    return false;
  }
  fingerprint.getTemplateCount();
  hasTemplates = fingerprint.templateCount > 0;
  Serial.print(F("Fingerprint re-probed successfully; templates: "));
  Serial.println(fingerprint.templateCount);
  showProductionNotice("FINGERPRINT OK", hasTemplates ? "READY FOR ENROLL" : "NO TEMPLATES");
  return true;
}

void serviceDuringEnrollment() {
  maintainGsm();
  maintainWifi();
  maintainMqtt();
  monitorLock();
}

bool enrollOneFingerprint(uint16_t slot) {
  setDeviceWorkflow(DeviceWorkflow::ENROLLING, "ENROLL", "PLACE FINGER");
  uint32_t started = millis();
  while (millis() - started < 30000 && fingerprint.getImage() != FINGERPRINT_OK) {
    serviceDuringEnrollment();
    delay(80);
  }
  if (millis() - started >= 30000 || fingerprint.image2Tz(1) != FINGERPRINT_OK) return false;
  setDeviceWorkflow(DeviceWorkflow::ENROLLING, "REMOVE FINGER", "WAIT");
  started = millis();
  while (millis() - started < 10000) {
    if (fingerprint.getImage() == FINGERPRINT_NOFINGER) break;
    serviceDuringEnrollment();
    delay(80);
  }
  if (millis() - started >= 10000) {
    showProductionNotice("ENROLL FAILED", "REMOVE FINGER");
    Serial.println(F("Enrollment timed out waiting for finger removal."));
    return false;
  }
  setDeviceWorkflow(DeviceWorkflow::ENROLLING, "SAME FINGER", "PLACE AGAIN");
  started = millis();
  while (millis() - started < 30000 && fingerprint.getImage() != FINGERPRINT_OK) {
    serviceDuringEnrollment();
    delay(80);
  }
  if (millis() - started >= 30000 || fingerprint.image2Tz(2) != FINGERPRINT_OK ||
      fingerprint.createModel() != FINGERPRINT_OK || fingerprint.storeModel(slot) != FINGERPRINT_OK) return false;
  return true;
}

bool enrollFingerprint(const String &name, const String &role, const String &employeeId, uint16_t &slot) {
  lastEnrollmentSlotCount = 0;
  uint16_t enrolledSlots[3] = {};
  enrollmentInProgress = true;
  for (uint8_t index = 0; index < 3; index++) {
    enrolledSlots[index] = findFreeSlot();
    if (enrolledSlots[index] == 0 || !enrollOneFingerprint(enrolledSlots[index])) {
      for (uint8_t cleanup = 0; cleanup < index; cleanup++) fingerprint.deleteModel(enrolledSlots[cleanup]);
      enrollmentInProgress = false;
      clearDeviceWorkflow();
      return false;
    }
    fingerprintNames.putString(String(enrolledSlots[index]).c_str(), name.c_str());
    fingerprintRoles.putString(String(enrolledSlots[index]).c_str(), role.c_str());
    fingerprintIds.putString(String(enrolledSlots[index]).c_str(), employeeId.c_str());
    fingerprintActive.putBool(String(enrolledSlots[index]).c_str(), true);
    authorizedSlots[enrolledSlots[index]] = true;
    setDeviceWorkflow(DeviceWorkflow::ENROLLING, "FINGER SAVED", String(index + 1) + "/3 NEXT");
  }
  slot = enrolledSlots[0];
  if (role == "ADMIN" && adminSlot() == 0) {
    setAdminSlot(enrolledSlots[0]);
    for (uint8_t index = 0; index < 3; index++) {
      devicePreferences.putUShort((String("admin_slot_") + index).c_str(), enrolledSlots[index]);
    }
  }
  lastEnrollmentSlotCount = 3;
  for (uint8_t index = 0; index < 3; index++) lastEnrollmentSlots[index] = enrolledSlots[index];
  fingerprintNames.putString(String(slot).c_str(), name.c_str());
  lastEnrollmentSlot = slot;
  lastEnrollmentName = name;
  lastEnrollmentRole = role;
  hasTemplates = true;
  enrollmentInProgress = false;
  clearDeviceWorkflow();
  return true;
}

bool fingerprintMatch() {
  if (!fingerprintReady) return false;
  const uint8_t imageResult = fingerprint.getImage();
  if (imageResult != FINGERPRINT_OK) return false;
  Serial.println(F("Fingerprint captured."));
  showLcdMomentary("FINGER DETECTED", "VERIFYING...");
  if (fingerprint.image2Tz() != FINGERPRINT_OK) {
    Serial.println(F("Fingerprint conversion failed."));
    showLcdMomentary("FINGERPRINT ERR", "TRY AGAIN");
    return false;
  }
  if (fingerprint.fingerSearch() != FINGERPRINT_OK) {
    Serial.println(F("Fingerprint not recognized."));
    showLcdMomentary("ACCESS DENIED", "NOT REGISTERED");
    return false;
  }
  activeEmployeeId = "";
  activeEmployeeName = slotName(fingerprint.fingerID);
  if (activeEmployeeName.length() == 0) activeEmployeeName = "Unknown user";
  if (!slotIsActive(fingerprint.fingerID)) return false;
  if (lockMode == LockMode::ADMIN && !isAdminSlot(fingerprint.fingerID)) return false;
  if (lockMode == LockMode::AUTHORIZED && !authorizedSlots[fingerprint.fingerID] && fingerprint.fingerID != adminSlot()) return false;
  activeEmployeeId = slotEmployeeId(fingerprint.fingerID);
  return true;
}

void monitorFingerprint() {
  static uint32_t cooldownUntil = 0;
  if (!fingerprintReady) {
    if (millis() - lastFingerprintProbeAt < 5000) return;
    lastFingerprintProbeAt = millis();
    fingerprintReady = fingerprint.verifyPassword();
    if (!fingerprintReady) {
      Serial.println(F("Fingerprint probe failed."));
      showLcdMomentary("FINGERPRINT OFF", "CHECK WIRING");
      return;
    }
    fingerprint.getTemplateCount();
    hasTemplates = fingerprint.templateCount > 0;
    Serial.print(F("Fingerprint detected; templates: "));
    Serial.println(fingerprint.templateCount);
    showLcdMomentary("FINGERPRINT OK", hasTemplates ? "READY" : "NO TEMPLATES");
  }
  if (millis() < cooldownUntil || !hasTemplates) return;
  if (fingerprintMatch()) {
    cooldownUntil = millis() + 2500;
    if (lockMode == LockMode::LOCK || !lockController.requestUnlock()) {
      showLcdMomentary("ACCESS DENIED", "MODE BLOCKED");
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
  const time_t nowEpoch = time(nullptr);
  const bool scheduledGuestEnded = guestScheduleActive && nowEpoch >= guestEndEpoch;
  const bool timedGuestEnded = guestUntilMillis > 0 && millis() >= guestUntilMillis;
  if (lockMode == LockMode::GUEST && (scheduledGuestEnded || timedGuestEnded)) {
    lockController.requestLock();
    lockMode = LockMode::AUTHORIZED;
    saveDeviceMode(lockMode);
    guestUntilMillis = 0;
    guestUntilEpoch = 0;
    guestScheduleActive = false;
    guestStartEpoch = 0;
    guestEndEpoch = 0;
    showLcdMomentary("GUEST ENDED", "AUTHORIZED");
    queueNewEvent("dashboard_command", "Guest window ended");
  }
  if (lockMode == LockMode::GUEST && guestScheduleActive && nowEpoch >= guestStartEpoch && nowEpoch < guestEndEpoch &&
      lockController.state() == LockState::LOCKED) {
    lockController.requestUnlock();
  }
  if (lockController.state() == LockState::UNLOCKED && lockMode == LockMode::AUTHORIZED &&
      millis() - unlockStartedAt >= DoorLockConfig::ACCESS_UNLOCK_HOLD_MS) {
    lockController.requestLock();
  }
}

void setup() {
  Serial.begin(115200);
  fingerprintSerial.begin(DoorLockConfig::FINGERPRINT_BAUD, SERIAL_8N1,
                          DoorLockConfig::FINGERPRINT_RX_PIN, DoorLockConfig::FINGERPRINT_TX_PIN);
  // This matches the known-working SIM900A test: UART2 at 9600 on GPIO 16/17.
  gsmSerial.begin(DoorLockConfig::GSM_BAUD, SERIAL_8N1,
                  DoorLockConfig::GSM_RX_PIN, DoorLockConfig::GSM_TX_PIN);
  gsmReady = false;
  gsmNotBeforeMs = millis() + DoorLockConfig::GSM_POWER_ON_SETTLE_MS;
  gsmStep = GsmStep::SETTLE;


  lcd.init(); lcd.backlight(); lcdReady = true;
  fingerprint.begin(DoorLockConfig::FINGERPRINT_BAUD);
  fingerprintReady = fingerprint.verifyPassword();
  lastFingerprintProbeAt = millis();
  if (fingerprintReady) {
    fingerprint.getTemplateCount();
    hasTemplates = fingerprint.templateCount > 0;
    Serial.print(F("Fingerprint ready; templates: "));
    Serial.println(fingerprint.templateCount);
  } else {
    Serial.println(F("Fingerprint not detected. Check DY50 power, TX/RX crossover, GPIO 26/27, and 57600 baud."));
  }
  fingerprintNames.begin("finger_names", false);
  fingerprintRoles.begin("finger_roles", false);
  fingerprintIds.begin("finger_ids", false);
  fingerprintActive.begin("finger_active", false);
  for (uint16_t slot = 1; slot < 128; slot++) {
    authorizedSlots[slot] = fingerprintActive.getBool(String(slot).c_str(), false);
  }
  loadWifiCredentials();
  loadDeviceMode();
  loadSmsPolicy();
  eventQueue.begin();
  if (DoorLockConfig::SERVO_STARTUP_TEST_ENABLED) showLcd("SERVO TEST", "CHECKING...");
  lockController.begin();
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");

  if (DoorLockConfig::MQTT_TLS_INSECURE) {
    tlsClient.setInsecure();
  } else {
    tlsClient.setCACert(DoorLockConfig::MQTT_CA_CERT);
  }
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
  maintainGsm();
  monitorFingerprint();
  monitorLock();
  maintainWifi();
  maintainMqtt();
  updateIdleDisplay();
  if (millis() - lastHeartbeat >= DoorLockConfig::HEARTBEAT_INTERVAL_MS) {
    lastHeartbeat = millis();
    publishStatus();
  }
}