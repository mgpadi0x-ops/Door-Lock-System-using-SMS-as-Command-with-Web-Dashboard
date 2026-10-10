
#include <ArduinoJson.h>
#include <LiquidCrystal_I2C.h>
#include <Preferences.h>
#define MQTT_MAX_PACKET_SIZE 2048
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Adafruit_Fingerprint.h>
#include <HardwareSerial.h>
#include <time.h>
#include <ESP32Servo.h>
#include <mbedtls/md.h>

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
  static constexpr uint8_t MAX_EVENTS = 128;
  void begin() { preferences_.begin("event_queue", false); cachedDepth_ = scanDepth(); }
  bool enqueue(const String &eventId, const String &payload, bool critical = false, bool priority = false);
  bool peek(String &eventId, String &payload) const;
  bool acknowledge(const String &eventId);
  uint8_t depth() const { return cachedDepth_; }
  bool hasCapacity(uint8_t count = 1) const { return count <= MAX_EVENTS - depth(); }
  bool nearFull() const { return depth() >= MAX_EVENTS - RESERVED_EVENTS; }

 private:
  static constexpr uint8_t RESERVED_EVENTS = 8;
  String key(uint8_t index, const char *suffix) const { return String(index) + suffix; }
  uint8_t scanDepth() const;
  uint8_t findIndex(const String &eventId) const;
  mutable Preferences preferences_;
  uint8_t cachedDepth_ = 0;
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
StaticJsonDocument<1536> mqttCommandDocument;
uint8_t templateTransferBuffer[768];
uint8_t templateCompareBuffer[768];

bool fingerprintReady = false;
bool gsmReady = false;
bool lcdReady = false;
bool hasTemplates = false;
bool enrollmentInProgress = false;
bool templateRestoreRequested = false;
bool templateRestoreDeferred = false;
bool deferredRestoreTransferPending = false;
String deferredRestoreTransferId;
bool metadataRestorePending = false;
String pendingTemplateBackupEventId;
String pendingTemplateBackupRevision;
bool pendingTemplateBackupAcknowledged = false;
uint16_t restoreExpectedCount = 0;
uint16_t restoreRequiredMinCount = 0;
uint16_t restoreCompletedCount = 0;
uint16_t restoreFailedCount = 0;
uint32_t lastTemplateBackupAttemptAt = 0;
uint32_t lastTemplateRestoreAttemptAt = 0;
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
String adminEnrollmentRequestId;
String adminEnrollmentAuthorizedName;
String adminEnrollmentEmployeeId;
String adminEnrollmentDecisionReason;
bool adminEnrollmentDecisionPending = false;
bool adminEnrollmentDecisionReady = false;
bool adminEnrollmentDecisionAccepted = false;
bool accessEventSent = false;
DeviceWorkflow deviceWorkflow = DeviceWorkflow::IDLE;
String deviceWorkflowDetail;
uint32_t unlockStartedAt = 0;
uint32_t lastWifiAttempt = 0;
uint32_t lastMqttAttempt = 0;
uint32_t lastHeartbeat = 0;
uint32_t lastEventPublishAttempt = 0;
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
void showProductionNotice(const String &line1, const String &line2 = "", bool persistent = false,
                          bool serialOutput = true);
void showEnrollmentResult(bool success, const String &detail);
void resumeIdleDisplay();
void collectIdleStatusMessages(String messages[], uint8_t &count);
void updateIdleDisplay();
void handleSms(const String &sender, String command);
bool queueEvent(const String &payload, const String &eventId, bool critical = false, bool priority = false);
uint8_t findEmployeeFingerprintSlots(const String &employeeId, uint16_t slots[3]);
void maintainWifi();
void maintainGsm();
void maintainMqtt();
void monitorLock();
bool fingerprintBackupTransportSecure();
String fingerprintSha256(const uint8_t *templateBytes, size_t templateLength);
String fingerprintBackupRevision(const String &templateHash, const String &employeeId,
                                 const String &name, const String &role, bool active, uint8_t format);
bool queueFingerprintRestoreRequest();
bool backupNextFingerprintTemplate();
bool restoreFingerprintTemplate(JsonObjectConst command);
bool queueFingerprintRestoreResult(const String &transferId, const String &employeeId,
                                   uint16_t slot, const String &revision, bool success, const String &reason);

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

bool EventQueue::enqueue(const String &eventId, const String &payload, bool critical, bool priority) {
  if (eventId.length() == 0 || payload.length() == 0) return false;
  if (findIndex(eventId) < MAX_EVENTS) return true;
  const uint8_t queued = depth();
  if (queued >= MAX_EVENTS || (!critical && queued >= MAX_EVENTS - RESERVED_EVENTS)) return false;

  uint32_t latestSequence = 0;
  for (uint8_t index = 0; index < MAX_EVENTS; index++) {
    if (preferences_.getString(key(index, "_id").c_str(), "").length() == 0) continue;
    latestSequence = max(latestSequence, preferences_.getULong(key(index, "_seq").c_str(), 0));
  }
  uint32_t sequence = latestSequence + 1;
  if (sequence == 0) sequence = 1;

  for (uint8_t index = 0; index < MAX_EVENTS; index++) {
    if (preferences_.getString(key(index, "_id").c_str(), "").length() == 0) {
      if (preferences_.putString(key(index, "_body").c_str(), payload) == 0) return false;
      if (preferences_.putULong(key(index, "_seq").c_str(), sequence) == 0) {
        preferences_.remove(key(index, "_body").c_str());
        return false;
      }
      if (preferences_.putBool(key(index, "_priority").c_str(), priority) == 0) {
        preferences_.remove(key(index, "_body").c_str());
        preferences_.remove(key(index, "_seq").c_str());
        return false;
      }
      if (preferences_.putString(key(index, "_id").c_str(), eventId) == 0) {
        preferences_.remove(key(index, "_body").c_str());
        preferences_.remove(key(index, "_seq").c_str());
        preferences_.remove(key(index, "_priority").c_str());
        return false;
      }
      cachedDepth_++;
      return true;
    }
  }
  return false;
}

bool EventQueue::peek(String &eventId, String &payload) const {
  uint8_t oldestIndex = MAX_EVENTS;
  uint32_t oldestSequence = UINT32_MAX;
  bool oldestIsPriority = false;
  for (uint8_t index = 0; index < MAX_EVENTS; index++) {
    if (preferences_.getString(key(index, "_id").c_str(), "").length() == 0) continue;
    const uint32_t sequence = preferences_.getULong(key(index, "_seq").c_str(), 0);
    const bool priority = preferences_.getBool(key(index, "_priority").c_str(), false);
    if (oldestIndex == MAX_EVENTS || (priority && !oldestIsPriority)
        || (priority == oldestIsPriority && sequence < oldestSequence)) {
      oldestIndex = index;
      oldestSequence = sequence;
      oldestIsPriority = priority;
    }
  }
  if (oldestIndex == MAX_EVENTS) { eventId = ""; payload = ""; return false; }
  eventId = preferences_.getString(key(oldestIndex, "_id").c_str(), "");
  payload = preferences_.getString(key(oldestIndex, "_body").c_str(), "");
  return payload.length() > 0;
}

bool EventQueue::acknowledge(const String &eventId) {
  const uint8_t index = findIndex(eventId);
  if (index >= MAX_EVENTS) return false;
  if (!preferences_.remove(key(index, "_id").c_str())) return false;
  preferences_.remove(key(index, "_body").c_str());
  preferences_.remove(key(index, "_seq").c_str());
  preferences_.remove(key(index, "_priority").c_str());
  if (cachedDepth_ > 0) cachedDepth_--;
  return true;
}

uint8_t EventQueue::scanDepth() const {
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

void clearGuestAccessPolicy() {
  devicePreferences.remove("guest_until");
  devicePreferences.remove("guest_start");
  devicePreferences.remove("guest_end");
  guestUntilEpoch = 0;
  guestStartEpoch = 0;
  guestEndEpoch = 0;
  guestUntilMillis = 0;
  guestScheduleActive = false;
}

bool saveGuestAccessPolicy(time_t untilEpoch, time_t startEpoch, time_t endEpoch) {
  return devicePreferences.putULong64("guest_until", (uint64_t)untilEpoch) > 0
      && devicePreferences.putULong64("guest_start", (uint64_t)startEpoch) > 0
      && devicePreferences.putULong64("guest_end", (uint64_t)endEpoch) > 0;
}

void loadDeviceMode() {
  devicePreferences.begin("device_config", false);
  const String savedMode = devicePreferences.getString("mode", "AUTHORIZED");
  LockMode restoredMode;
  if (!parseLockMode(savedMode, restoredMode)) {
    lockMode = LockMode::AUTHORIZED;
    clearGuestAccessPolicy();
    saveDeviceMode(lockMode);
    return;
  }
  if (isPersistentAccessMode(restoredMode)) {
    lockMode = restoredMode;
  } else {
    lockMode = LockMode::AUTHORIZED;
    saveDeviceMode(lockMode);
  }
  guestUntilMillis = 0;
  guestUntilEpoch = (time_t)devicePreferences.getULong64("guest_until", 0);
  guestStartEpoch = (time_t)devicePreferences.getULong64("guest_start", 0);
  guestEndEpoch = (time_t)devicePreferences.getULong64("guest_end", 0);
  guestScheduleActive = lockMode == LockMode::GUEST && guestStartEpoch > 0 && guestEndEpoch > guestStartEpoch;
  if (lockMode != LockMode::GUEST) clearGuestAccessPolicy();
}

bool saveDeviceMode(LockMode mode) {
  return devicePreferences.putString("mode", lockModeName(mode)) > 0;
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

bool setAdminSlot(uint16_t slot) { return devicePreferences.putUShort("admin_slot", slot) > 0; }

bool isAdminSlot(uint16_t slot) {
  const String roleKey = String(slot);
  if (fingerprintRoles.isKey(roleKey.c_str())) return slotRole(slot) == "ADMIN";
  for (uint8_t index = 0; index < 3; index++) {
    if (devicePreferences.getUShort((String("admin_slot_") + index).c_str(), 0) == slot) return true;
  }
  return slot == adminSlot();
}

bool guestAccessActive(time_t nowEpoch) {
  if (lockMode != LockMode::GUEST || nowEpoch < 1700000000) return false;
  if (guestScheduleActive) return nowEpoch >= guestStartEpoch && nowEpoch < guestEndEpoch;
  return guestUntilEpoch > 0 && nowEpoch < guestUntilEpoch;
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

bool authorizeAdminSmsEnrollment(const String &sender, const String &requestedName,
                                 const String &command, String &authorizedName,
                                 String &employeeId, String &reason) {
  if (!fingerprintBackupTransportSecure()) {
    reason = "Secure MQTT is not configured";
    return false;
  }
  if (WiFi.status() != WL_CONNECTED || !mqtt.connected()) {
    reason = "Dashboard connection required to verify admin";
    return false;
  }

  const String requestId = newId("admin-enroll");
  StaticJsonDocument<512> document;
  document["event_id"] = requestId;
  document["event_type"] = "admin_enrollment_request";
  document["request_id"] = requestId;
  document["device_id"] = DoorLockConfig::DEVICE_ID;
  document["sender_phone"] = sender;
  document["requested_name"] = requestedName;
  document["command_raw"] = command;
  String payload;
  serializeJson(document, payload);
  const String topic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/events";

  adminEnrollmentRequestId = requestId;
  adminEnrollmentDecisionPending = true;
  adminEnrollmentDecisionReady = false;
  adminEnrollmentDecisionAccepted = false;
  if (!mqtt.publish(topic.c_str(), payload.c_str(), false)) {
    Serial.println(F("Admin enrollment authorization request publish failed"));
    adminEnrollmentDecisionPending = false;
    reason = "Could not contact dashboard to verify admin";
    return false;
  }
  Serial.print(F("Admin enrollment authorization requested: "));
  Serial.println(requestId);

  const uint32_t startedAt = millis();
  while (millis() - startedAt < 30000 && !adminEnrollmentDecisionReady) {
    monitorLock();
    maintainWifi();
    if (!mqtt.connected() || WiFi.status() != WL_CONNECTED) break;
    mqtt.loop();
    delay(10);
  }

  const bool accepted = adminEnrollmentDecisionReady && adminEnrollmentDecisionAccepted;
  if (accepted) {
    authorizedName = adminEnrollmentAuthorizedName;
    employeeId = adminEnrollmentEmployeeId;
    reason = adminEnrollmentDecisionReason;
  } else if (adminEnrollmentDecisionReady) {
    reason = adminEnrollmentDecisionReason;
  } else {
    reason = "Timed out waiting for dashboard admin verification";
  }
  adminEnrollmentDecisionPending = false;
  adminEnrollmentDecisionReady = false;
  adminEnrollmentRequestId = "";
  return accepted;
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
  if (enrollmentInProgress) {
    queueSmsEvent(sender, command, false, "Enrollment in progress; retry after enrollment completes");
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
      if (!eventQueue.hasCapacity(2)) {
        showProductionNotice("EVENT QUEUE FULL", "ENROLL NOT STARTED");
        queueSmsEvent(sender, command, false, "Event queue full; enrollment not started");
        return;
      }
      String employeeId = newId("employee");
      if (role == "ADMIN") {
        String authorizedName;
        String authorizedEmployeeId;
        String authorizationReason;
        if (!authorizeAdminSmsEnrollment(sender, name, command, authorizedName, authorizedEmployeeId, authorizationReason)) {
          Serial.print(F("Admin fingerprint enrollment denied: "));
          Serial.println(authorizationReason);
          if (authorizationReason.startsWith("NO ADMIN ADDED/EXIST")) {
            showProductionNotice("NO ADMIN/EXIST", "CHECK DASHBOARD");
          } else if (authorizationReason == "Admin fingerprint is already enrolled") {
            showProductionNotice("ADMIN ENROLLED", "ALREADY REGISTERED");
          } else {
            showProductionNotice("ADMIN VERIFY ERR", "CHECK MQTT/WIFI");
          }
          queueSmsEvent(sender, command, false, authorizationReason);
          return;
        }
        name = authorizedName;
        employeeId = authorizedEmployeeId;
      }
      lastEnrollmentName = name;
      lastEnrollmentRole = role;
      lastEnrollmentPhone = role == "ADMIN" ? sender : "";
      if (!ensureFingerprintReady()) {
        showProductionNotice("ENROLLMENT FAILED", "SENSOR NOT READY");
        const String eventId = newId("enroll");
        queueEvent(eventPayload(eventId, "enrollment_failed",
          "Fingerprint sensor not ready or not responding", employeeId, false), eventId, true, true);
        queueSmsEvent(sender, command, false, "Fingerprint sensor not ready");
        publishStatus();
        return;
      }
      uint16_t slot = 0;
      const bool success = enrollFingerprint(name, role, employeeId, slot);
      const String eventId = newId("enroll");
            const bool resultQueued = queueEvent(eventPayload(eventId, success ? "enrollment_success" : "enrollment_failed",
              success ? "Fingerprint enrolled" : "Fingerprint enrollment failed",
              employeeId, success), eventId, true);
            if (success && !resultQueued) showProductionNotice("SYNC FAILED", "ENROLL SAVED LOCALLY");
            const String smsReason = !resultQueued && success
          ? "Enrollment saved locally but dashboard sync could not be queued"
          : (success ? "Fingerprint enrollment accepted" : "Fingerprint enrollment failed");
            queueSmsEvent(sender, command, success, smsReason);
      publishStatus();
          showEnrollmentResult(success, success ? name : "CHECK SENSOR");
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
        showProductionNotice("GSM OFFLINE", "NO AT RESPONSE", false, false);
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

void showProductionNotice(const String &line1, const String &line2, bool persistent, bool serialOutput) {
  if (serialOutput) {
    Serial.print(F("PROD: "));
    Serial.print(line1);
    if (line2.length() > 0) {
      Serial.print(F(" | "));
      Serial.println(line2);
    } else {
      Serial.println();
    }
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
  if (eventQueue.nearFull()) {
    messages[count++] = "EVENT QUEUE NEAR FULL";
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

  // MQTT connection and publish success are different states. A live socket can
  // still fail to send a JSON payload if it exceeds the PubSubClient packet size
  // limit. The default library limit is 256 bytes, which is too small for some
  // device event payloads; we increase it above and explicitly guard against
  // oversized payloads so the queue can fail loudly instead of looking like a
  // silent broker disconnect.
  if (payload.length() > MQTT_MAX_PACKET_SIZE - 64) {
    Serial.print(F("MQTT payload too large for queue: "));
    Serial.print(payload.length());
    Serial.print(F(" bytes, limit="));
    Serial.print(MQTT_MAX_PACKET_SIZE - 64);
    Serial.print(F(" bytes for event "));
    Serial.println(eventId);
    return false;
  }

  const String topic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/events";
  if (!mqtt.publish(topic.c_str(), payload.c_str(), false)) {
    Serial.print(F("MQTT publish failed for event "));
    Serial.print(eventId);
    Serial.print(F(" (payload bytes="));
    Serial.print(payload.length());
    Serial.print(F(", topic bytes="));
    Serial.print(topic.length());
    Serial.print(F(", buffer bytes="));
    Serial.print(mqtt.getBufferSize());
    Serial.print(F(", connected="));
    Serial.print(mqtt.connected() ? F("yes") : F("no"));
    Serial.print(F(", state="));
    Serial.print(mqtt.state());
    Serial.println(F(")"));
    return false;
  }
  Serial.print(F("MQTT event published live: "));
  Serial.println(eventId);
  return true;
}

bool queueEvent(const String &payload, const String &eventId, bool critical, bool priority) {
  if (!eventQueue.enqueue(eventId, payload, critical, priority)) {
    showLcdMomentary(eventQueue.depth() >= EventQueue::MAX_EVENTS ? "EVENT QUEUE FULL" : "QUEUE NEAR FULL", "CHECK MQTT");
    Serial.print(F("Event persistence failed; id="));
    Serial.print(eventId);
    Serial.print(F(" depth="));
    Serial.println(eventQueue.depth());
    return false;
  }

  Serial.print(F("Event queued for retry: "));
  Serial.println(eventId);
  return true;
}

bool queueNewEvent(const char *eventType, const String &detail, const String &employeeId = "", bool success = true) {
  const String eventId = newId("event");
  const bool critical = String(eventType).startsWith("enrollment_");
  return queueEvent(eventPayload(eventId, eventType, detail, employeeId, success), eventId, critical, critical);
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
  if (millis() - lastEventPublishAttempt < 2000) return;

  String eventId;
  String payload;
  if (!eventQueue.peek(eventId, payload)) return;

  lastEventPublishAttempt = millis();
  StaticJsonDocument<128> eventMetadata;
  const char *eventType = "unknown";
  if (deserializeJson(eventMetadata, payload) == DeserializationError::Ok) {
    eventType = eventMetadata["event_type"] | "unknown";
  }
  Serial.print(F("MQTT event retrying: id="));
  Serial.print(eventId);
  Serial.print(F(" type="));
  Serial.println(eventType);
  if (!publishEventPayload(eventId, payload)) {
    Serial.println(F("MQTT event publish failed; event remains queued."));
  }
}

void mqttCallback(char *topic, byte *message, unsigned int length) {
  String body;
  body.reserve(length + 1);
  for (unsigned int index = 0; index < length; index++) body += (char)message[index];

  const String ackPrefix = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/ack/";
  if (String(topic).startsWith(ackPrefix)) {
    const String ackEventId = String(topic).substring(ackPrefix.length());
    if (ackEventId.length() > 0 && ackEventId == pendingTemplateBackupEventId) {
      StaticJsonDocument<160> ackDocument;
      if (deserializeJson(ackDocument, body) == DeserializationError::Ok
          && String(ackDocument["template_revision"] | "") == pendingTemplateBackupRevision) {
        pendingTemplateBackupAcknowledged = true;
        Serial.println(F("FP backup: matching backend revision acknowledgement received"));
      }
    }
    if (ackEventId.length() > 0) {
      const bool removed = eventQueue.acknowledge(ackEventId);
      Serial.print(F("MQTT ACK received: id="));
      Serial.print(ackEventId);
      Serial.print(F(" queue_removed="));
      Serial.println(removed ? F("yes") : F("no"));
      if (ackEventId == devicePreferences.getString("restore_event", "")) {
        devicePreferences.remove("restore_event");
      }
      if (deferredRestoreTransferPending && ackEventId == deferredRestoreTransferId) {
        Serial.print(F("FP restore: deferred transfer drained: "));
        Serial.println(ackEventId);
        deferredRestoreTransferPending = false;
        deferredRestoreTransferId = "";
      }
    }
    publishStatus();
    return;
  }

  mqttCommandDocument.clear();
  StaticJsonDocument<1536> &document = mqttCommandDocument;
  if (deserializeJson(document, body) != DeserializationError::Ok) return;
  const char *type = document["type"] | "";
  const String commandId = document["command_id"] | "";
  Serial.print(F("MQTT command received: type=")); Serial.println(type);
  if (strcmp(type, "ADMIN_ENROLLMENT_AUTH") == 0) {
    const String requestId = document["request_id"] | "";
    if (adminEnrollmentDecisionPending && requestId == adminEnrollmentRequestId) {
      adminEnrollmentDecisionAccepted = document["accepted"] | false;
      adminEnrollmentDecisionReason = document["reason"] | "Admin verification failed";
      adminEnrollmentAuthorizedName = document["name"] | "";
      adminEnrollmentEmployeeId = document["employee_id"] | "";
      adminEnrollmentDecisionReady = true;
      Serial.print(F("Admin enrollment authorization result: "));
      Serial.println(adminEnrollmentDecisionAccepted ? F("approved") : F("rejected"));
      if (!adminEnrollmentDecisionAccepted) Serial.println(adminEnrollmentDecisionReason);
    } else {
      Serial.print(F("Ignored stale admin authorization response: "));
      Serial.println(requestId);
    }
    return;
  }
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
    queueEvent(payload, ack["event_id"].as<String>(), true, true);
  };
  if (strcmp(type, "RESTORE_TEMPLATE") == 0) {
    if (enrollmentInProgress) {
      if (!deferredRestoreTransferPending) {
        deferredRestoreTransferId = document["transfer_id"] | "";
        if (deferredRestoreTransferId.length() == 0) {
          deferredRestoreTransferId = devicePreferences.getString("restore_event", "");
        }
        deferredRestoreTransferPending = true;
        restoreCompletedCount = 0;
        restoreFailedCount = 0;
      }
      templateRestoreDeferred = true;
      templateRestoreRequested = false;
      Serial.print(F("FP restore: deferring transfer during enrollment: "));
      Serial.println(deferredRestoreTransferId);
      return;
    }
    if (deferredRestoreTransferPending) {
      Serial.print(F("FP restore: ignoring deferred transfer slot until request ACK: "));
      Serial.println(document["fingerprint_slot"] | 0);
      return;
    }
    const String transferId = document["transfer_id"] | "";
    const String employeeId = document["employee_id"] | "";
    const String templateRevision = document["template_revision"] | "";
    const uint16_t slot = document["fingerprint_slot"] | 0;
    Serial.print(F("FP restore command received: slot=")); Serial.print(slot);
    Serial.print(F(" transfer=")); Serial.println(transferId);
    const bool restored = restoreFingerprintTemplate(document.as<JsonObjectConst>());
    if (restored) restoreCompletedCount++;
    else restoreFailedCount++;
    if (!queueFingerprintRestoreResult(transferId, employeeId, slot, templateRevision, restored,
          restored ? "Template restored and verified" : "Template restore failed")) {
      Serial.println(F("Could not queue fingerprint restore result."));
    }
    Serial.print(F("FP restore slot result: slot=")); Serial.print(slot);
    Serial.println(restored ? F(" success") : F(" failed"));
    return;
  }
  if (strcmp(type, "RESTORE_COMPLETE") == 0) {
    if (enrollmentInProgress) {
      if (!deferredRestoreTransferPending) {
        deferredRestoreTransferId = document["transfer_id"] | "";
        if (deferredRestoreTransferId.length() == 0) {
          deferredRestoreTransferId = devicePreferences.getString("restore_event", "");
        }
        deferredRestoreTransferPending = true;
        restoreCompletedCount = 0;
        restoreFailedCount = 0;
      }
      templateRestoreDeferred = true;
      templateRestoreRequested = false;
      Serial.print(F("FP restore: deferring completion during enrollment: "));
      Serial.println(deferredRestoreTransferId);
      return;
    }
    if (deferredRestoreTransferPending) {
      Serial.print(F("FP restore: ignoring stale completion until request ACK: "));
      Serial.println(deferredRestoreTransferId);
      restoreCompletedCount = 0;
      restoreFailedCount = 0;
      return;
    }
    restoreExpectedCount = document["template_count"] | 0;
    Serial.print(F("FP restore manifest: expected=")); Serial.print(restoreExpectedCount);
    Serial.print(F(" applied=")); Serial.print(restoreCompletedCount);
    Serial.print(F(" failed=")); Serial.print(restoreFailedCount);
    Serial.print(F(" local_minimum=")); Serial.println(restoreRequiredMinCount);
    if (restoreCompletedCount == restoreExpectedCount && restoreFailedCount == 0
      && restoreExpectedCount >= restoreRequiredMinCount) {
      metadataRestorePending = false;
      templateRestoreDeferred = false;
      devicePreferences.remove("restore_pending");
      showProductionNotice("USER RESTORE OK", String(restoreExpectedCount) + " TEMPLATES");
    } else {
      metadataRestorePending = true;
      templateRestoreRequested = false;
      Serial.println(F("FP restore incomplete: fingerprint access remains blocked; retry scheduled"));
      showProductionNotice("RESTORE INCOMPLETE", "RECONNECT MQTT");
    }
    publishStatus();
    restoreCompletedCount = 0;
    restoreFailedCount = 0;
    return;
  }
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
      queueEvent(payload, ack["event_id"].as<String>(), true, true);
    }
    return;
  }
  if (enrollmentInProgress && isEnrollmentCommand) {
    const String requestedEmployeeId = document["employee_id"] | document["emp_id"] | "";
    if (requestedEmployeeId.length() > 0 && requestedEmployeeId == enrollmentEmployeeId) return;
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
  } else if (strcmp(type, "ADMIN_FP_RECONCILE") == 0) {
    const String employeeId = document["employee_id"] | "";
    bool success = employeeId.length() > 0 && !enrollmentInProgress && ensureFingerprintReady();
    if (success) {
      for (uint16_t slot = 1; slot < 128; slot++) {
        if (slotEmployeeId(slot) != employeeId) continue;

        const String slotKey = String(slot);
        const bool hasMetadata = fingerprintNames.isKey(slotKey.c_str())
            || fingerprintRoles.isKey(slotKey.c_str())
            || fingerprintIds.isKey(slotKey.c_str())
            || fingerprintActive.isKey(slotKey.c_str());
        if (!hasMetadata) continue;

        const uint8_t loadStatus = fingerprint.loadModel(slot);
        if (loadStatus == FINGERPRINT_OK) {
          const uint8_t deleteStatus = fingerprint.deleteModel(slot);
          if (deleteStatus != FINGERPRINT_OK) {
            success = false;
            continue;
          }
        } else if (loadStatus != FINGERPRINT_BADLOCATION && loadStatus != FINGERPRINT_DBRANGEFAIL) {
          success = false;
          continue;
        }

        fingerprintNames.remove(slotKey.c_str());
        fingerprintRoles.remove(slotKey.c_str());
        fingerprintIds.remove(slotKey.c_str());
        fingerprintActive.remove(slotKey.c_str());
        devicePreferences.remove((String("allow_") + slot).c_str());
        authorizedSlots[slot] = false;
        for (uint8_t adminIndex = 0; adminIndex < 3; adminIndex++) {
          const String adminKey = String("admin_slot_") + adminIndex;
          if (devicePreferences.getUShort(adminKey.c_str(), 0) == slot) devicePreferences.remove(adminKey.c_str());
        }
        if (devicePreferences.getUShort("admin_slot", 0) == slot) devicePreferences.putUShort("admin_slot", 0);
      }
      fingerprint.getTemplateCount();
      hasTemplates = fingerprint.templateCount > 0;
    }
    acknowledgeCommand(success, success
      ? "Admin fingerprint templates reconciled"
      : "Admin fingerprint reconciliation failed; retry is safe");
    publishStatus();
  } else if (strcmp(type, "DELETE_USER") == 0) {
    const uint16_t slot = document["fingerprint_slot"] | 0;
    uint16_t slotsToDelete[3] = {};
    uint8_t deleteCount = 0;
    bool success = slot > 0 && slot < 128 && fingerprintReady;
    JsonArray slots = document["fingerprint_slots"].as<JsonArray>();
    if (slots.isNull()) {
      slotsToDelete[deleteCount++] = slot;
    } else {
      if (slots.size() == 0 || slots.size() > 3) success = false;
      for (JsonVariant value : slots) {
        const uint16_t deleteSlot = value.as<uint16_t>();
        if (deleteSlot == 0 || deleteSlot >= 128 || deleteCount >= 3) {
          success = false;
          continue;
        }
        bool duplicate = false;
        for (uint8_t index = 0; index < deleteCount; index++) duplicate |= slotsToDelete[index] == deleteSlot;
        if (duplicate) success = false;
        else slotsToDelete[deleteCount++] = deleteSlot;
      }
    }
    bool includesPrimarySlot = false;
    for (uint8_t index = 0; index < deleteCount; index++) includesPrimarySlot |= slotsToDelete[index] == slot;
    success = success && deleteCount > 0 && includesPrimarySlot;
    bool allDeleted = success;
    if (success) {
      for (uint8_t index = 0; index < deleteCount; index++) {
        const uint16_t deleteSlot = slotsToDelete[index];
        const String slotKey = String(deleteSlot);
        const bool hasMetadata = fingerprintNames.isKey(slotKey.c_str())
            || fingerprintRoles.isKey(slotKey.c_str())
            || fingerprintIds.isKey(slotKey.c_str())
            || fingerprintActive.isKey(slotKey.c_str());
        if (hasMetadata && fingerprint.deleteModel(deleteSlot) != FINGERPRINT_OK) {
          allDeleted = false;
          continue;
        }
        fingerprintNames.remove(slotKey.c_str());
        fingerprintRoles.remove(slotKey.c_str());
        fingerprintIds.remove(slotKey.c_str());
        fingerprintActive.remove(slotKey.c_str());
        devicePreferences.remove((String("allow_") + deleteSlot).c_str());
        authorizedSlots[deleteSlot] = false;
        for (uint8_t adminIndex = 0; adminIndex < 3; adminIndex++) {
          const String adminKey = String("admin_slot_") + adminIndex;
          if (devicePreferences.getUShort(adminKey.c_str(), 0) == deleteSlot) devicePreferences.remove(adminKey.c_str());
        }
        if (devicePreferences.getUShort("admin_slot", 0) == deleteSlot) devicePreferences.putUShort("admin_slot", 0);
      }
      fingerprint.getTemplateCount();
      hasTemplates = fingerprint.templateCount > 0;
    }
    acknowledgeCommand(allDeleted, allDeleted ? "Fingerprint deleted" : "Some fingerprint slots could not be deleted; retry is safe");
    publishStatus();
  } else if (strcmp(type, "UPDATE_USER") == 0) {
    const uint16_t slot = document["fingerprint_slot"] | 0;
    const String updatedName = document["name"] | "Unknown";
    const String updatedRole = document["role"] | "AUTHORIZED";
    const String updatedId = document["employee_id"] | "";
    const bool updatedActive = document["active"] | true;
    uint16_t slotsToUpdate[3] = {};
    uint8_t updateCount = 0;
    bool success = slot > 0 && slot < 128 && updatedName.length() > 0 && updatedName.length() <= 40
                   && (updatedRole == "ADMIN" || updatedRole == "AUTHORIZED") && updatedId.length() > 0;
    JsonArray updateSlots = document["fingerprint_slots"].as<JsonArray>();
    if (updateSlots.isNull()) {
      slotsToUpdate[updateCount++] = slot;
    } else {
      if (updateSlots.size() == 0 || updateSlots.size() > 3) success = false;
      for (JsonVariant value : updateSlots) {
        const uint16_t updateSlot = value.as<uint16_t>();
        if (updateSlot == 0 || updateSlot >= 128 || updateCount >= 3) {
          success = false;
          continue;
        }
        bool duplicate = false;
        for (uint8_t index = 0; index < updateCount; index++) duplicate |= slotsToUpdate[index] == updateSlot;
        if (duplicate) success = false;
        else slotsToUpdate[updateCount++] = updateSlot;
      }
    }
    bool includesPrimarySlot = false;
    for (uint8_t index = 0; index < updateCount; index++) includesPrimarySlot |= slotsToUpdate[index] == slot;
    success = success && updateCount > 0 && includesPrimarySlot;

    String previousNames[3];
    String previousRoles[3];
    String previousIds[3];
    bool hadName[3] = {};
    bool hadRole[3] = {};
    bool hadId[3] = {};
    bool hadActive[3] = {};
    bool previousActive[3] = {};
    bool metadataWriteStarted = false;
    if (success) {
      for (uint8_t index = 0; index < updateCount; index++) {
        const String slotKey = String(slotsToUpdate[index]);
        hadName[index] = fingerprintNames.isKey(slotKey.c_str());
        hadRole[index] = fingerprintRoles.isKey(slotKey.c_str());
        hadId[index] = fingerprintIds.isKey(slotKey.c_str());
        hadActive[index] = fingerprintActive.isKey(slotKey.c_str());
        previousNames[index] = fingerprintNames.getString(slotKey.c_str(), "");
        previousRoles[index] = fingerprintRoles.getString(slotKey.c_str(), "");
        previousIds[index] = fingerprintIds.getString(slotKey.c_str(), "");
        previousActive[index] = fingerprintActive.getBool(slotKey.c_str(), false);
      }
      for (uint8_t index = 0; index < updateCount; index++) {
        const String slotKey = String(slotsToUpdate[index]);
        metadataWriteStarted = true;
        if (fingerprintNames.putString(slotKey.c_str(), updatedName.c_str()) == 0
            || fingerprintRoles.putString(slotKey.c_str(), updatedRole.c_str()) == 0
            || fingerprintIds.putString(slotKey.c_str(), updatedId.c_str()) == 0
          || fingerprintActive.putBool(slotKey.c_str(), updatedActive) == 0) {
          success = false;
          break;
        }
      }
    }
    if (!success) {
      if (metadataWriteStarted) {
        auto restoreString = [](Preferences &preferences, const String &key, bool existed, const String &value) {
          if (existed) preferences.putString(key.c_str(), value.c_str());
          else preferences.remove(key.c_str());
        };
        for (uint8_t index = 0; index < updateCount; index++) {
          const String slotKey = String(slotsToUpdate[index]);
          restoreString(fingerprintNames, slotKey, hadName[index], previousNames[index]);
          restoreString(fingerprintRoles, slotKey, hadRole[index], previousRoles[index]);
          restoreString(fingerprintIds, slotKey, hadId[index], previousIds[index]);
          if (hadActive[index]) fingerprintActive.putBool(slotKey.c_str(), previousActive[index]);
          else fingerprintActive.remove(slotKey.c_str());
        }
      }
    }
    acknowledgeCommand(success, success ? "User updated" : "User update failed");
    publishStatus();
  } else if (strcmp(type, "ACCESS_POLICY") == 0) {
    String mode = document["mode"] | "AUTHORIZED";
    LockMode requestedMode;
    const bool validMode = parseLockMode(mode, requestedMode);
    if (!validMode || !isPersistentAccessMode(requestedMode)) {
      acknowledgeCommand(false, "Invalid or non-persistent mode");
      return;
    }

    time_t requestedUntilEpoch = 0;
    time_t requestedStartEpoch = 0;
    time_t requestedEndEpoch = 0;
    uint32_t requestedGuestMinutes = 0;
    bool requestedScheduleActive = false;
    bool policyValid = true;
    if (requestedMode == LockMode::GUEST) {
      requestedGuestMinutes = document["minutes"] | 0;
      JsonArray schedule = document["schedule"].as<JsonArray>();
      const bool hasDuration = requestedGuestMinutes > 0;
      const bool hasSchedule = !schedule.isNull();
      if (hasDuration == hasSchedule || (hasSchedule && schedule.size() != 1) || requestedGuestMinutes > 525600) policyValid = false;

      if (policyValid && hasDuration) {
        requestedUntilEpoch = document["guest_until_epoch"] | 0;
        if (requestedUntilEpoch == 0) {
          const time_t nowEpoch = time(nullptr);
          if (nowEpoch < 1700000000) policyValid = false;
            else requestedUntilEpoch = nowEpoch + (time_t)requestedGuestMinutes * 60;
        }
        if (requestedUntilEpoch < 1700000000
            || (time(nullptr) >= 1700000000 && requestedUntilEpoch <= time(nullptr))) policyValid = false;
      } else if (policyValid && hasSchedule) {
        const String startIso = schedule[0]["start"] | "";
        const String endIso = schedule[0]["end"] | "";
        requestedStartEpoch = parseIso8601Utc(startIso);
        requestedEndEpoch = parseIso8601Utc(endIso);
        if (!document["schedule_start_epoch"].isNull()) {
          requestedStartEpoch = document["schedule_start_epoch"] | 0;
        }
        if (!document["schedule_end_epoch"].isNull()) {
          requestedEndEpoch = document["schedule_end_epoch"] | 0;
        }
        requestedScheduleActive = requestedStartEpoch >= 1700000000
          && requestedEndEpoch > requestedStartEpoch
          && (time(nullptr) < 1700000000 || requestedEndEpoch > time(nullptr));
        policyValid = requestedScheduleActive;
      }
    }

    bool requestedSlots[128] = {};
    JsonArray allowedSlots = document["allowed_slots"].as<JsonArray>();
    if (requestedMode == LockMode::AUTHORIZED && allowedSlots.isNull()) policyValid = false;
    if (requestedMode == LockMode::AUTHORIZED && !allowedSlots.isNull()) {
      for (JsonVariant value : allowedSlots) {
        const uint16_t slot = value.as<uint16_t>();
        if (slot == 0 || slot >= 128) {
          policyValid = false;
          break;
        }
        requestedSlots[slot] = true;
      }
    }
    if (!policyValid) {
      acknowledgeCommand(false, "Invalid guest policy or authorized slot list");
      return;
    }

    bool changedSlots[128] = {};
    bool hadAllowedSlot[128] = {};
    bool previousSlots[128] = {};
    const bool previousAllowlistSet = devicePreferences.getBool("allowlist_set", false);
    bool slotsSaved = true;
    if (requestedMode == LockMode::AUTHORIZED) {
      for (uint16_t slot = 1; slot < 128; slot++) {
        const String slotKey = String(slot);
        if (!fingerprintNames.isKey(slotKey.c_str())) continue;
        const String allowKey = String("allow_") + slot;
        hadAllowedSlot[slot] = devicePreferences.isKey(allowKey.c_str());
        previousSlots[slot] = devicePreferences.getBool(allowKey.c_str(), authorizedSlots[slot]);
        if (previousAllowlistSet && previousSlots[slot] == requestedSlots[slot]) continue;
        if (devicePreferences.putBool(allowKey.c_str(), requestedSlots[slot]) == 0) {
          slotsSaved = false;
          break;
        }
        changedSlots[slot] = true;
      }
      if (slotsSaved && !previousAllowlistSet && devicePreferences.putBool("allowlist_set", true) == 0) {
        slotsSaved = false;
      }
    }
    auto rollbackAuthorizedSlots = [&]() {
      for (uint16_t slot = 1; slot < 128; slot++) {
        if (!changedSlots[slot]) continue;
        const String allowKey = String("allow_") + slot;
        if (hadAllowedSlot[slot]) devicePreferences.putBool(allowKey.c_str(), previousSlots[slot]);
        else devicePreferences.remove(allowKey.c_str());
      }
      if (!previousAllowlistSet) devicePreferences.remove("allowlist_set");
    };
    if (!slotsSaved) {
      rollbackAuthorizedSlots();
      acknowledgeCommand(false, "Authorized slots could not be persisted");
      return;
    }

    const time_t previousUntilEpoch = guestUntilEpoch;
    const time_t previousStartEpoch = guestStartEpoch;
    const time_t previousEndEpoch = guestEndEpoch;
    const LockMode previousMode = lockMode;
    if (requestedMode == LockMode::GUEST
        && !saveGuestAccessPolicy(requestedUntilEpoch, requestedStartEpoch, requestedEndEpoch)) {
      rollbackAuthorizedSlots();
      if (previousMode == LockMode::GUEST) saveGuestAccessPolicy(previousUntilEpoch, previousStartEpoch, previousEndEpoch);
      else clearGuestAccessPolicy();
      acknowledgeCommand(false, "Guest policy could not be persisted");
      return;
    }
    if (!saveDeviceMode(requestedMode)) {
      rollbackAuthorizedSlots();
      if (requestedMode == LockMode::GUEST) {
        if (previousMode == LockMode::GUEST) saveGuestAccessPolicy(previousUntilEpoch, previousStartEpoch, previousEndEpoch);
        else clearGuestAccessPolicy();
      }
      acknowledgeCommand(false, "Access mode could not be persisted");
      return;
    }

    lockMode = requestedMode;
    if (requestedMode == LockMode::AUTHORIZED) {
      for (uint16_t slot = 1; slot < 128; slot++) authorizedSlots[slot] = requestedSlots[slot];
    }
    guestUntilMillis = 0;
    guestUntilEpoch = requestedUntilEpoch;
    guestStartEpoch = requestedStartEpoch;
    guestEndEpoch = requestedEndEpoch;
    guestScheduleActive = requestedScheduleActive;
    if (requestedMode != LockMode::GUEST) clearGuestAccessPolicy();
    if (requestedMode == LockMode::GUEST && guestAccessActive(time(nullptr))) lockController.requestUnlock();

    acknowledgeCommand(true, "Access policy applied");
    publishStatus();
  } else if (strcmp(type, "REGISTER") == 0 || strcmp(type, "ENROLL") == 0) {
    if (!eventQueue.hasCapacity(2)) {
      showProductionNotice("EVENT QUEUE FULL", "ENROLL NOT STARTED");
      acknowledgeCommand(false, "Event queue full; enrollment not started");
      return;
    }
    enrollmentEmployeeId = document["employee_id"] | document["emp_id"] | newId("employee");
    enrollmentName = document["name"] | "Unknown";
    enrollmentRole = document["role"] | "AUTHORIZED";
    uint16_t existingSlots[3] = {};
    const uint8_t existingSlotCount = findEmployeeFingerprintSlots(enrollmentEmployeeId, existingSlots);
    if (existingSlotCount > 0) {
      bool existingEnrollmentMatches = existingSlotCount == 3;
      for (uint8_t index = 0; existingEnrollmentMatches && index < 3; index++) {
        existingEnrollmentMatches = slotName(existingSlots[index]) == enrollmentName
            && slotRole(existingSlots[index]) == enrollmentRole;
      }
      if (!existingEnrollmentMatches) {
        acknowledgeCommand(false, "Employee has partial or conflicting fingerprint slots; reconcile before enrollment");
        return;
      }
      lastEnrollmentName = enrollmentName;
      lastEnrollmentRole = enrollmentRole;
      lastEnrollmentSlot = existingSlots[0];
      lastEnrollmentSlotCount = 3;
      for (uint8_t index = 0; index < 3; index++) lastEnrollmentSlots[index] = existingSlots[index];
      const bool resultQueued = queueNewEvent("enrollment_success", "Fingerprint already enrolled", enrollmentEmployeeId, true);
      acknowledgeCommand(resultQueued, resultQueued ? "Enrollment already completed" : "Enrollment result could not be persisted");
      return;
    }
    lastEnrollmentName = enrollmentName;
    lastEnrollmentRole = enrollmentRole;
    lastEnrollmentSlot = 0;
    lastEnrollmentSlotCount = 0;
    if (!ensureFingerprintReady()) {
      const bool resultQueued = queueNewEvent(
        "enrollment_failed", "Fingerprint sensor not ready or not responding", enrollmentEmployeeId, false);
      acknowledgeCommand(false, resultQueued
        ? "Fingerprint sensor not ready"
        : "Fingerprint sensor not ready; failure event could not be queued");
      publishStatus();
      return;
    }
    enrollmentInProgress = true;
    setDeviceWorkflow(DeviceWorkflow::ENROLLING, "ENROLL", "STARTING...");
    enrollmentPhone = document["phone"] | "";
    lastEnrollmentPhone = enrollmentPhone;
    const String name = enrollmentName;
    const String role = enrollmentRole;
    const String employeeId = enrollmentEmployeeId;
    uint16_t slot = 0;
    const bool success = enrollFingerprint(name, role, employeeId, slot);
    enrollmentInProgress = false;
    const bool resultQueued = queueNewEvent(success ? "enrollment_success" : "enrollment_failed",
                  success ? "Fingerprint enrolled" : "Fingerprint enrollment failed", employeeId, success);
    if (success && !resultQueued) showProductionNotice("SYNC FAILED", "ENROLL SAVED LOCALLY");
    acknowledgeCommand(success && resultQueued,
               success ? (resultQueued ? "Enrollment complete" : "Enrollment saved locally; sync result was not persisted")
                   : "Enrollment failed");
    publishStatus();
        showEnrollmentResult(success, success ? name : "CHECK SENSOR");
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
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  if (strlen(DoorLockConfig::MQTT_HOST) == 0) {
    Serial.println(F("MQTT: host is empty."));
    return;
  }
  if (mqtt.connected()) {
    if (metadataRestorePending && templateRestoreRequested
        && devicePreferences.getString("restore_event", "").length() == 0
        && lastTemplateRestoreAttemptAt > 0
        && millis() - lastTemplateRestoreAttemptAt >= 120000UL) {
      Serial.println(F("FP restore completion timed out; retrying request"));
      templateRestoreRequested = false;
    }
    if (!templateRestoreRequested && !enrollmentInProgress && !deferredRestoreTransferPending
      && fingerprintBackupTransportSecure()
      && (metadataRestorePending || !hasTemplates || templateRestoreDeferred)) {
      templateRestoreRequested = queueFingerprintRestoreRequest();
    }
    mqtt.loop();
    publishQueuedEvents();
    backupNextFingerprintTemplate();
    return;
  }
  static bool waitingForTime = false;
  if (time(nullptr) < 1700000000) {
    if (!waitingForTime) Serial.println(F("MQTT: waiting for system time before TLS verification."));
    waitingForTime = true;
    return;
  }
  waitingForTime = false;
  if (millis() - lastMqttAttempt < DoorLockConfig::MQTT_RETRY_INTERVAL_MS) return;
  lastMqttAttempt = millis();
  String clientId = "doorlock";
  for (const char *character = DoorLockConfig::DEVICE_ID;
       *character != '\0' && clientId.length() < 23; character++) {
    if ((*character >= 'a' && *character <= 'z') || (*character >= 'A' && *character <= 'Z')
        || (*character >= '0' && *character <= '9')) {
      clientId += *character;
    }
  }
  const String commandTopic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/commands";
  const String ackTopic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/ack/+";
  Serial.print(F("MQTT: connecting to "));
  Serial.print(DoorLockConfig::MQTT_HOST);
  Serial.print(F(":"));
  Serial.println(DoorLockConfig::MQTT_PORT);
  Serial.print(F("MQTT: client ID="));
  Serial.print(clientId);
  Serial.print(F(" length="));
  Serial.println(clientId.length());
  if (mqtt.connect(clientId.c_str(), DoorLockConfig::MQTT_USERNAME, DoorLockConfig::MQTT_PASSWORD)) {
    mqtt.subscribe(commandTopic.c_str(), 1);
    mqtt.subscribe(ackTopic.c_str(), 1);
    Serial.println(F("MQTT: connected."));
    publishStatus();
  } else {
    Serial.print(F("MQTT: connect failed, state="));
    Serial.print(mqtt.state());
    Serial.print(F(" client_id="));
    Serial.println(clientId);
    char tlsError[128] = {};
    const int tlsErrorCode = tlsClient.lastError(tlsError, sizeof(tlsError));
    Serial.print(F("MQTT: TLS/socket error="));
    Serial.print(tlsErrorCode);
    Serial.print(F(" "));
    Serial.println(tlsError);
  }
}

String slotName(uint16_t slot) { return fingerprintNames.getString(String(slot).c_str(), ""); }

uint8_t findEmployeeFingerprintSlots(const String &employeeId, uint16_t slots[3]) {
  uint8_t count = 0;
  if (employeeId.length() == 0) return count;
  for (uint16_t slot = 1; slot < 128; slot++) {
    if (slotEmployeeId(slot) != employeeId) continue;
    if (count < 3) slots[count] = slot;
    count++;
  }
  return count;
}

int findFreeSlot() {
  if (!fingerprintReady) return 0;
  fingerprint.getParameters();
  const uint16_t maximum = min((uint16_t) fingerprint.capacity, (uint16_t) 127);
  for (uint16_t slot = 1; slot <= maximum; slot++) {
    if (fingerprint.loadModel(slot) != FINGERPRINT_OK) return slot;
  }
  return 0;
}

bool fingerprintBackupTransportSecure() {
  return !DoorLockConfig::MQTT_TLS_INSECURE && strlen(DoorLockConfig::MQTT_CA_CERT) > 0;
}

String encodeBase64(const uint8_t *data, size_t length) {
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  String encoded;
  encoded.reserve(((length + 2) / 3) * 4);
  for (size_t index = 0; index < length; index += 3) {
    const uint32_t value = ((uint32_t)data[index] << 16)
        | ((index + 1 < length ? (uint32_t)data[index + 1] : 0) << 8)
        | (index + 2 < length ? data[index + 2] : 0);
    encoded += alphabet[(value >> 18) & 0x3F];
    encoded += alphabet[(value >> 12) & 0x3F];
    encoded += index + 1 < length ? alphabet[(value >> 6) & 0x3F] : '=';
    encoded += index + 2 < length ? alphabet[value & 0x3F] : '=';
  }
  return encoded;
}

int base64Value(char character) {
  if (character >= 'A' && character <= 'Z') return character - 'A';
  if (character >= 'a' && character <= 'z') return character - 'a' + 26;
  if (character >= '0' && character <= '9') return character - '0' + 52;
  if (character == '+') return 62;
  if (character == '/') return 63;
  return -1;
}

void logFingerprintTransferStatus(const char *stage, uint8_t status) {
  Serial.print(F("FP transfer "));
  Serial.print(stage);
  Serial.print(F(" status=0x"));
  Serial.println(status, HEX);
}

bool decodeBase64(const String &encoded, uint8_t *output, size_t capacity, size_t &outputLength) {
  outputLength = 0;
  if (encoded.length() == 0 || encoded.length() % 4 != 0) return false;
  for (size_t index = 0; index < encoded.length(); index += 4) {
    const bool lastBlock = index + 4 == encoded.length();
    const int first = base64Value(encoded[index]);
    const int second = base64Value(encoded[index + 1]);
    const bool thirdPadding = encoded[index + 2] == '=';
    const bool fourthPadding = encoded[index + 3] == '=';
    const int third = thirdPadding ? 0 : base64Value(encoded[index + 2]);
    const int fourth = fourthPadding ? 0 : base64Value(encoded[index + 3]);
    if (first < 0 || second < 0 || third < 0 || fourth < 0
        || (!lastBlock && (thirdPadding || fourthPadding)) || (thirdPadding && !fourthPadding)) return false;
    const uint32_t value = ((uint32_t)first << 18) | ((uint32_t)second << 12)
        | ((uint32_t)third << 6) | (uint32_t)fourth;
    const size_t bytes = thirdPadding ? 1 : (fourthPadding ? 2 : 3);
    if (outputLength + bytes > capacity) return false;
    output[outputLength++] = (uint8_t)(value >> 16);
    if (bytes > 1) output[outputLength++] = (uint8_t)(value >> 8);
    if (bytes > 2) output[outputLength++] = (uint8_t)value;
  }
  return outputLength >= 32;
}

bool readFingerprintTemplate(uint16_t slot, uint8_t *output, size_t capacity, size_t &outputLength) {
  outputLength = 0;
  Serial.print(F("FP transfer: reading slot "));
  Serial.println(slot);
  uint8_t status = fingerprint.setPacketSize(FINGERPRINT_PACKET_SIZE_32);
  if (status != FINGERPRINT_OK) { logFingerprintTransferStatus("set-packet-size", status); return false; }
  status = fingerprint.loadModel(slot);
  if (status != FINGERPRINT_OK) { logFingerprintTransferStatus("load-slot", status); return false; }
  status = fingerprint.getModel();
  if (status != FINGERPRINT_OK) { logFingerprintTransferStatus("request-upload", status); return false; }
  const uint32_t startedAt = millis();
  uint8_t seed = 0;
  uint16_t packetCount = 0;
  while (millis() - startedAt < 8000) {
    Adafruit_Fingerprint_Packet packet(FINGERPRINT_DATAPACKET, 0, &seed);
    status = fingerprint.getStructuredPacket(&packet, 1000);
    if (status != FINGERPRINT_OK) { logFingerprintTransferStatus("receive-packet", status); return false; }
    packetCount++;
    if (packet.type != FINGERPRINT_DATAPACKET && packet.type != FINGERPRINT_ENDDATAPACKET) {
      Serial.print(F("FP transfer: unexpected packet type=0x")); Serial.println(packet.type, HEX); return false;
    }
    if (packet.length < 2) { Serial.println(F("FP transfer: packet shorter than checksum")); return false; }
    const size_t payloadLength = packet.length - 2;
    uint16_t checksum = (packet.length >> 8) + (packet.length & 0xFF) + packet.type;
    for (size_t index = 0; index < payloadLength; index++) checksum += packet.data[index];
    const uint16_t receivedChecksum = ((uint16_t)packet.data[payloadLength] << 8) | packet.data[payloadLength + 1];
    if (checksum != receivedChecksum) { Serial.print(F("FP transfer: checksum mismatch packet=")); Serial.println(packetCount); return false; }
    if (payloadLength > capacity - outputLength) { Serial.println(F("FP transfer: template exceeds buffer")); return false; }
    memcpy(output + outputLength, packet.data, payloadLength);
    outputLength += payloadLength;
    monitorLock();
    if (packet.type == FINGERPRINT_ENDDATAPACKET) {
      const bool validLength = outputLength >= 32;
      Serial.print(F("FP transfer: read complete bytes=")); Serial.print(outputLength);
      Serial.print(F(" packets=")); Serial.print(packetCount);
      Serial.print(F(" valid=")); Serial.println(validLength ? F("yes") : F("no"));
      return validLength;
    }
  }
  Serial.println(F("FP transfer: timed out waiting for end packet"));
  return false;
}

bool writeFingerprintTemplate(const uint8_t *data, size_t length) {
  Serial.print(F("FP transfer: writing template bytes=")); Serial.println(length);
  if (length < 32 || length > 768) { Serial.println(F("FP transfer: invalid template length")); return false; }
  const uint8_t packetSizeStatus = fingerprint.setPacketSize(FINGERPRINT_PACKET_SIZE_32);
  if (packetSizeStatus != FINGERPRINT_OK) { logFingerprintTransferStatus("set-packet-size", packetSizeStatus); return false; }
  const uint8_t commandData[] = {0x09, 0x01};
  Adafruit_Fingerprint_Packet command(FINGERPRINT_COMMANDPACKET, sizeof(commandData), (uint8_t *)commandData);
  fingerprint.writeStructuredPacket(command);
  uint8_t seed = 0;
  Adafruit_Fingerprint_Packet response(FINGERPRINT_ACKPACKET, 0, &seed);
  uint8_t status = fingerprint.getStructuredPacket(&response, 1500);
  if (status != FINGERPRINT_OK) { logFingerprintTransferStatus("download-start-ack", status); return false; }
  if (response.type != FINGERPRINT_ACKPACKET || response.data[0] != FINGERPRINT_OK) {
    Serial.print(F("FP transfer: download start rejected, packet type=0x")); Serial.print(response.type, HEX);
    Serial.print(F(" sensor status=0x")); Serial.println(response.data[0], HEX); return false;
  }

  size_t offset = 0;
  while (offset < length) {
    const size_t chunkLength = min((size_t)32, length - offset);
    const uint8_t packetType = offset + chunkLength == length
        ? FINGERPRINT_ENDDATAPACKET : FINGERPRINT_DATAPACKET;
    Adafruit_Fingerprint_Packet packet(packetType, chunkLength, (uint8_t *)(data + offset));
    fingerprint.writeStructuredPacket(packet);
    offset += chunkLength;
    monitorLock();
  }
  status = fingerprint.getStructuredPacket(&response, 2000);
  if (status != FINGERPRINT_OK) { logFingerprintTransferStatus("download-finish-ack", status); return false; }
  if (response.type != FINGERPRINT_ACKPACKET || response.data[0] != FINGERPRINT_OK) {
    Serial.print(F("FP transfer: download finish rejected, packet type=0x")); Serial.print(response.type, HEX);
    Serial.print(F(" sensor status=0x")); Serial.println(response.data[0], HEX); return false;
  }
  Serial.println(F("FP transfer: sensor accepted template download"));
  return true;
}

bool queueFingerprintTemplateBackup(uint16_t slot, const String &name, const String &role,
                                    const String &employeeId, bool active = true) {
  Serial.print(F("FP backup: starting slot=")); Serial.println(slot);
  if (!fingerprintBackupTransportSecure()) {
    Serial.println(F("FP backup failed: MQTT TLS certificate verification is disabled or CA is empty"));
    showProductionNotice("BACKUP DISABLED", "SET MQTT CA CERT");
    return false;
  }
  if (!mqtt.connected()) { Serial.println(F("FP backup failed: MQTT is disconnected")); return false; }
  size_t templateLength = 0;
  if (!readFingerprintTemplate(slot, templateTransferBuffer, sizeof(templateTransferBuffer), templateLength)) {
    Serial.print(F("FP backup failed: sensor template read failed, slot=")); Serial.println(slot);
    return false;
  }
  mqttCommandDocument.clear();
  StaticJsonDocument<1536> &document = mqttCommandDocument;
  const String eventId = newId("template");
  document["event_id"] = eventId;
  document["event_type"] = "fingerprint_template_backup";
  document["device_id"] = DoorLockConfig::DEVICE_ID;
  document["fingerprint_slot"] = slot;
  document["employee_id"] = employeeId;
  document["name"] = name;
  document["role"] = role;
  document["active"] = active;
  document["template_format"] = 1;
  const String templateHash = fingerprintSha256(templateTransferBuffer, templateLength);
  const String revision = fingerprintBackupRevision(templateHash, employeeId, name, role, active, 1);
  if (templateHash.length() != 64 || revision.length() != 64) {
    Serial.println(F("FP backup failed: could not calculate template revision"));
    return false;
  }
  document["template_sha256"] = templateHash;
  document["template_revision"] = revision;
  document["template_data"] = encodeBase64(templateTransferBuffer, templateLength);
  String payload;
  const size_t payloadLength = measureJson(document);
  if (payloadLength > MQTT_MAX_PACKET_SIZE - 64) {
    Serial.print(F("FP backup failed: MQTT payload too large bytes=")); Serial.println(payloadLength);
    return false;
  }
  serializeJson(document, payload);
  const String topic = String(DoorLockConfig::MQTT_TOPIC_PREFIX) + "/" + DoorLockConfig::DEVICE_ID + "/events";
  Serial.print(F("FP backup: publishing slot=")); Serial.print(slot);
  Serial.print(F(" template_bytes=")); Serial.print(templateLength);
  Serial.print(F(" mqtt_bytes=")); Serial.println(payload.length());
  pendingTemplateBackupEventId = eventId;
  pendingTemplateBackupRevision = revision;
  pendingTemplateBackupAcknowledged = false;
  if (!mqtt.publish(topic.c_str(), payload.c_str(), false)) {
    Serial.print(F("FP backup failed: MQTT publish returned false, state=")); Serial.println(mqtt.state());
    pendingTemplateBackupEventId = "";
    pendingTemplateBackupRevision = "";
    return false;
  }
  Serial.println(F("FP backup: waiting up to 20 seconds for database acknowledgement"));
  const uint32_t startedAt = millis();
  while (millis() - startedAt < 20000 && !pendingTemplateBackupAcknowledged) {
    monitorLock();
    maintainGsm();
    maintainWifi();
    if (WiFi.status() != WL_CONNECTED || !mqtt.connected()) break;
    mqtt.loop();
    delay(10);
  }
  bool acknowledged = pendingTemplateBackupAcknowledged;
  pendingTemplateBackupEventId = "";
  pendingTemplateBackupRevision = "";
  pendingTemplateBackupAcknowledged = false;
  if (acknowledged) {
    size_t currentLength = 0;
    const bool metadataStillMatches = slotEmployeeId(slot) == employeeId
        && slotName(slot) == name && slotRole(slot) == role && slotIsActive(slot) == active;
    const bool templateStillMatches = metadataStillMatches
        && readFingerprintTemplate(slot, templateCompareBuffer, sizeof(templateCompareBuffer), currentLength)
        && fingerprintBackupRevision(fingerprintSha256(templateCompareBuffer, currentLength),
             slotEmployeeId(slot), slotName(slot), slotRole(slot), slotIsActive(slot), 1) == revision;
    const String syncKey = String("sr") + slot;
    if (templateStillMatches && devicePreferences.putString(syncKey.c_str(), revision.c_str()) > 0
        && devicePreferences.getString(syncKey.c_str(), "") == revision) {
      lastTemplateBackupAttemptAt = 0;
      Serial.print(F("FP backup complete: database acknowledged revision for slot=")); Serial.println(slot);
    } else {
      acknowledged = false;
      Serial.print(F("FP backup not marked synced: slot changed during transfer, slot=")); Serial.println(slot);
    }
  } else {
    Serial.print(F("FP backup failed: no database acknowledgement, slot=")); Serial.print(slot);
    Serial.print(F(" elapsed_ms=")); Serial.print(millis() - startedAt);
    Serial.print(F(" wifi=")); Serial.print(WiFi.status() == WL_CONNECTED ? F("connected") : F("disconnected"));
    Serial.print(F(" mqtt=")); Serial.println(mqtt.connected() ? F("connected") : F("disconnected"));
  }
  return acknowledged;
}

bool backupNextFingerprintTemplate() {
  if (!mqtt.connected() || !fingerprintReady || enrollmentInProgress || metadataRestorePending
      || !fingerprintBackupTransportSecure()
      || (lastTemplateBackupAttemptAt > 0 && millis() - lastTemplateBackupAttemptAt < 10000)) return false;
  for (uint16_t slot = 1; slot < 128; slot++) {
    const String slotKey = String(slot);
    if (!fingerprintNames.isKey(slotKey.c_str())
        || devicePreferences.getString((String("sr") + slot).c_str(), "").length() == 64) continue;
    lastTemplateBackupAttemptAt = millis();
    const String employeeId = slotEmployeeId(slot);
    const String name = slotName(slot);
    const String role = slotRole(slot);
    if (employeeId.length() == 0 || name.length() == 0 || (role != "ADMIN" && role != "AUTHORIZED")) {
      Serial.print(F("FP backfill skipped: incomplete local metadata, slot=")); Serial.println(slot);
      return false;
    }
    Serial.print(F("FP backfill: uploading existing slot=")); Serial.println(slot);
    return queueFingerprintTemplateBackup(slot, name, role, employeeId, slotIsActive(slot));
  }
  return false;
}

bool queueFingerprintRestoreRequest() {
  if (!fingerprintBackupTransportSecure()) {
    Serial.println(F("FP restore unavailable: configure MQTT CA and enable certificate verification"));
    return false;
  }
  if (devicePreferences.getString("restore_event", "").length() > 0) {
    restoreRequiredMinCount = fingerprint.templateCount;
    Serial.println(F("FP restore: resuming persisted restore request"));
    return true;
  }
  if (!eventQueue.hasCapacity()) { Serial.println(F("FP restore deferred: event queue full")); return false; }
  if (lastTemplateRestoreAttemptAt > 0 && millis() - lastTemplateRestoreAttemptAt < 30000) return false;
  restoreExpectedCount = 0;
  restoreRequiredMinCount = fingerprint.templateCount;
  restoreCompletedCount = 0;
  restoreFailedCount = 0;
  const String eventId = newId("restore");
  StaticJsonDocument<256> document;
  document["event_id"] = eventId;
  document["event_type"] = "fingerprint_restore_request";
  document["device_id"] = DoorLockConfig::DEVICE_ID;
  document["template_format"] = 1;
  String payload;
  serializeJson(document, payload);
  if (!queueEvent(payload, eventId, true, true)) {
    Serial.println(F("FP restore failed: could not persist restore request"));
    return false;
  }
  devicePreferences.putBool("restore_pending", true);
  devicePreferences.putString("restore_event", eventId.c_str());
  metadataRestorePending = true;
  showProductionNotice("RESTORING USERS", "WAIT FOR SYNC");
  lastTemplateRestoreAttemptAt = millis();
  Serial.print(F("FP restore requested: local_sensor_templates=")); Serial.print(restoreRequiredMinCount);
  Serial.print(F(" event=")); Serial.println(eventId);
  return true;
}

bool queueFingerprintRestoreResult(const String &transferId, const String &employeeId,
                                   uint16_t slot, const String &revision, bool success, const String &reason) {
  const String eventId = newId("restore-result");
  StaticJsonDocument<384> document;
  document["event_id"] = eventId;
  document["event_type"] = "fingerprint_template_restore_result";
  document["device_id"] = DoorLockConfig::DEVICE_ID;
  document["transfer_id"] = transferId;
  document["employee_id"] = employeeId;
  document["fingerprint_slot"] = slot;
  document["template_revision"] = revision;
  document["success"] = success;
  document["reason"] = reason;
  String payload;
  serializeJson(document, payload);
  const bool queued = queueEvent(payload, eventId, true, true);
  Serial.print(F("FP restore result queued=")); Serial.print(queued ? F("yes") : F("no"));
  Serial.print(F(" slot=")); Serial.print(slot);
  Serial.print(F(" success=")); Serial.println(success ? F("yes") : F("no"));
  return queued;
}

bool matchesTemplateSha256(const uint8_t *templateBytes, size_t templateLength, const String &expectedHash) {
  return expectedHash.length() == 64
      && fingerprintSha256(templateBytes, templateLength).equalsIgnoreCase(expectedHash);
}

String fingerprintSha256(const uint8_t *templateBytes, size_t templateLength) {
  const mbedtls_md_info_t *digestInfo = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  uint8_t digest[32];
  if (digestInfo == nullptr || mbedtls_md(digestInfo, templateBytes, templateLength, digest) != 0) return "";

  static const char hexDigits[] = "0123456789abcdef";
  char actualHash[65];
  for (size_t index = 0; index < sizeof(digest); index++) {
    actualHash[index * 2] = hexDigits[digest[index] >> 4];
    actualHash[index * 2 + 1] = hexDigits[digest[index] & 0x0F];
  }
  actualHash[64] = '\0';
  return String(actualHash);
}

String fingerprintBackupRevision(const String &templateHash, const String &employeeId,
                                 const String &name, const String &role, bool active, uint8_t format) {
  String identity;
  identity.reserve(employeeId.length() + name.length() + role.length() + templateHash.length() + 48);
  identity += String(employeeId.length()) + ":" + employeeId + "|";
  identity += String(name.length()) + ":" + name + "|";
  identity += String(role.length()) + ":" + role + "|";
  identity += active ? "1|" : "0|";
  identity += String(format) + "|" + templateHash;
  return fingerprintSha256(reinterpret_cast<const uint8_t *>(identity.c_str()), identity.length());
}

bool restoreFingerprintTemplate(JsonObjectConst command) {
  const uint16_t slot = command["fingerprint_slot"] | 0;
  const String employeeId = command["employee_id"] | "";
  const String name = command["name"] | "";
  const String role = command["role"] | "";
  const String encoded = command["template_data"] | "";
  const String expectedHash = command["template_sha256"] | "";
  const String expectedRevision = command["template_revision"] | "";
  const bool active = command["active"] | false;
  const uint8_t format = command["template_format"] | 0;
  size_t templateLength = 0;
  Serial.print(F("FP restore: processing slot=")); Serial.print(slot);
  Serial.print(F(" format=")); Serial.print(format);
  Serial.print(F(" encoded_bytes=")); Serial.println(encoded.length());
  if (!fingerprintBackupTransportSecure()) { Serial.println(F("FP restore failed: MQTT TLS is not verified")); return false; }
  if (slot == 0 || slot >= 128 || employeeId.length() == 0 || name.length() == 0 || name.length() > 40
      || (role != "ADMIN" && role != "AUTHORIZED") || format != 1) {
    Serial.println(F("FP restore failed: invalid slot, identity metadata, role, or template format"));
    return false;
  }
  if (!decodeBase64(encoded, templateTransferBuffer, sizeof(templateTransferBuffer), templateLength)) {
    Serial.println(F("FP restore failed: invalid base64 or template size"));
    return false;
  }
  if (!matchesTemplateSha256(templateTransferBuffer, templateLength, expectedHash)) {
    Serial.println(F("FP restore failed: template SHA-256 mismatch"));
    return false;
  }
  const String templateHash = fingerprintSha256(templateTransferBuffer, templateLength);
  const String revision = fingerprintBackupRevision(templateHash, employeeId, name, role, active, format);
  if (revision.length() != 64 || (expectedRevision.length() > 0 && expectedRevision != revision)) {
    Serial.println(F("FP restore failed: template revision mismatch"));
    return false;
  }
  Serial.print(F("FP restore: decoded template bytes=")); Serial.println(templateLength);

  bool matchesExisting = false;
  const uint8_t existingStatus = fingerprint.loadModel(slot);
  if (existingStatus == FINGERPRINT_OK) {
    size_t existingLength = 0;
    if (!readFingerprintTemplate(slot, templateCompareBuffer, sizeof(templateCompareBuffer), existingLength)) {
      Serial.println(F("FP restore failed: could not compare existing sensor slot"));
      return false;
    }
    matchesExisting = existingLength == templateLength
        && memcmp(templateCompareBuffer, templateTransferBuffer, templateLength) == 0;
    if (!matchesExisting) {
      Serial.println(F("FP restore: existing slot differs; replacing it"));
      const uint8_t deleteStatus = fingerprint.deleteModel(slot);
      if (deleteStatus != FINGERPRINT_OK) { logFingerprintTransferStatus("delete-replaced-slot", deleteStatus); return false; }
    } else {
      Serial.println(F("FP restore: existing sensor template already matches"));
    }
  } else if (existingStatus != FINGERPRINT_BADLOCATION && existingStatus != FINGERPRINT_DBRANGEFAIL) {
    logFingerprintTransferStatus("check-existing-slot", existingStatus);
    return false;
  }
  if (!matchesExisting) {
    if (!writeFingerprintTemplate(templateTransferBuffer, templateLength)) return false;
    const uint8_t storeStatus = fingerprint.storeModel(slot);
    if (storeStatus != FINGERPRINT_OK) { logFingerprintTransferStatus("store-restored-slot", storeStatus); return false; }
    size_t verifiedLength = 0;
    if (!readFingerprintTemplate(slot, templateCompareBuffer, sizeof(templateCompareBuffer), verifiedLength)) {
      Serial.println(F("FP restore failed: could not read template back after store"));
      return false;
    }
    if (verifiedLength != templateLength
        || memcmp(templateCompareBuffer, templateTransferBuffer, templateLength) != 0) {
      Serial.println(F("FP restore failed: read-back bytes do not match database template"));
      return false;
    }
  }

  const String slotKey = String(slot);
  if (fingerprintNames.putString(slotKey.c_str(), name.c_str()) == 0) { Serial.println(F("FP restore failed: could not save slot name")); return false; }
  if (fingerprintRoles.putString(slotKey.c_str(), role.c_str()) == 0) { Serial.println(F("FP restore failed: could not save slot role")); return false; }
  if (fingerprintIds.putString(slotKey.c_str(), employeeId.c_str()) == 0) { Serial.println(F("FP restore failed: could not save employee ID")); return false; }
  if (fingerprintActive.putBool(slotKey.c_str(), active) == 0) { Serial.println(F("FP restore failed: could not save active flag")); return false; }
  if (devicePreferences.getBool("allowlist_set", false)
      && devicePreferences.putBool((String("allow_") + slot).c_str(), active) == 0) {
    Serial.println(F("FP restore failed: could not save allowlist flag"));
    return false;
  }
  authorizedSlots[slot] = active;
  const String syncKey = String("sr") + slot;
  if (expectedRevision.length() > 0) devicePreferences.putString(syncKey.c_str(), revision.c_str());
  else devicePreferences.remove(syncKey.c_str());
  if (role == "ADMIN" && adminSlot() == 0) setAdminSlot(slot);
  fingerprint.getTemplateCount();
  hasTemplates = fingerprint.templateCount > 0;
  Serial.print(F("FP restore complete: slot=")); Serial.print(slot);
  Serial.print(F(" sensor_templates=")); Serial.println(fingerprint.templateCount);
  return true;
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
  monitorLock();
  maintainGsm();
  maintainWifi();
  maintainMqtt();
  monitorLock();
}

void showEnrollmentResult(bool success, const String &detail) {
  setDeviceWorkflow(DeviceWorkflow::SYSTEM_ALERT,
                    success ? "ENROLLMENT OK" : "ENROLLMENT FAILED", detail);
  const uint32_t started = millis();
  while (millis() - started < 2500) {
    monitorLock();
    maintainGsm();
    maintainWifi();
    delay(20);
  }
  clearDeviceWorkflow();
}

bool enrollOneFingerprint(uint16_t slot) {
  setDeviceWorkflow(DeviceWorkflow::ENROLLING, "ENROLL", "PLACE FINGER");
  uint32_t started = millis();
  while (millis() - started < 30000 && fingerprint.getImage() != FINGERPRINT_OK) {
    serviceDuringEnrollment();
    delay(80);
  }
  if (millis() - started >= 30000) {
    Serial.println(F("Enrollment failed: timed out waiting for first fingerprint capture."));
    return false;
  }
  uint8_t status = fingerprint.image2Tz(1);
  if (status != FINGERPRINT_OK) {
    Serial.print(F("Enrollment failed: first image conversion status=0x")); Serial.println(status, HEX);
    return false;
  }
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
  if (millis() - started >= 30000) {
    Serial.println(F("Enrollment failed: timed out waiting for second fingerprint capture."));
    return false;
  }
  status = fingerprint.image2Tz(2);
  if (status != FINGERPRINT_OK) {
    Serial.print(F("Enrollment failed: second image conversion status=0x")); Serial.println(status, HEX);
    return false;
  }
  status = fingerprint.createModel();
  if (status != FINGERPRINT_OK) {
    Serial.print(F("Enrollment failed: fingerprint model creation status=0x")); Serial.println(status, HEX);
    return false;
  }
  status = fingerprint.storeModel(slot);
  if (status != FINGERPRINT_OK) {
    Serial.print(F("Enrollment failed: sensor store status=0x")); Serial.println(status, HEX);
    return false;
  }
  return true;
}

bool enrollFingerprint(const String &name, const String &role, const String &employeeId, uint16_t &slot) {
  lastEnrollmentSlotCount = 0;
  lastEnrollmentSlot = 0;
  lastEnrollmentName = name;
  lastEnrollmentRole = role;
  uint16_t enrolledSlots[3] = {};
  const bool hadAdminSlot = devicePreferences.isKey("admin_slot");
  const uint16_t previousAdminSlot = devicePreferences.getUShort("admin_slot", 0);
  bool hadAdminSubslot[3] = {};
  uint16_t previousAdminSubslots[3] = {};
  for (uint8_t index = 0; index < 3; index++) {
    const String key = String("admin_slot_") + index;
    hadAdminSubslot[index] = devicePreferences.isKey(key.c_str());
    previousAdminSubslots[index] = devicePreferences.getUShort(key.c_str(), 0);
  }
  bool adminSlotWriteAttempted = false;
  enrollmentInProgress = true;
  auto rollbackEnrollment = [&](uint8_t count) {
    for (uint8_t cleanup = 0; cleanup < count; cleanup++) {
      const uint16_t cleanupSlot = enrolledSlots[cleanup];
      if (cleanupSlot == 0) continue;
      fingerprint.deleteModel(cleanupSlot);
      const String slotKey = String(cleanupSlot);
      fingerprintNames.remove(slotKey.c_str());
      fingerprintRoles.remove(slotKey.c_str());
      fingerprintIds.remove(slotKey.c_str());
      fingerprintActive.remove(slotKey.c_str());
      devicePreferences.remove((String("allow_") + cleanupSlot).c_str());
      authorizedSlots[cleanupSlot] = false;
    }
    if (adminSlotWriteAttempted) {
      if (hadAdminSlot) devicePreferences.putUShort("admin_slot", previousAdminSlot);
      else devicePreferences.remove("admin_slot");
      for (uint8_t index = 0; index < 3; index++) {
        const String key = String("admin_slot_") + index;
        if (hadAdminSubslot[index]) devicePreferences.putUShort(key.c_str(), previousAdminSubslots[index]);
        else devicePreferences.remove(key.c_str());
      }
    }
    fingerprint.getTemplateCount();
    hasTemplates = fingerprint.templateCount > 0;
  };
  for (uint8_t index = 0; index < 3; index++) {
    enrolledSlots[index] = findFreeSlot();
    if (enrolledSlots[index] == 0 || !enrollOneFingerprint(enrolledSlots[index])) {
      Serial.print(enrolledSlots[index] == 0
        ? F("Enrollment rollback: no free fingerprint slot for scan ")
        : F("Enrollment rollback: sensor enrollment failed for slot "));
      Serial.println(index + 1);
      rollbackEnrollment(index + (enrolledSlots[index] > 0 ? 1 : 0));
      enrollmentInProgress = false;
      clearDeviceWorkflow();
      return false;
    }
    const String slotKey = String(enrolledSlots[index]);
    const bool metadataSaved = fingerprintNames.putString(slotKey.c_str(), name.c_str()) > 0
        && fingerprintRoles.putString(slotKey.c_str(), role.c_str()) > 0
        && fingerprintIds.putString(slotKey.c_str(), employeeId.c_str()) > 0
        && fingerprintActive.putBool(slotKey.c_str(), true) > 0
        && (!devicePreferences.getBool("allowlist_set", false)
          || devicePreferences.putBool((String("allow_") + enrolledSlots[index]).c_str(), true) > 0);
    if (!metadataSaved) {
          Serial.print(F("Enrollment rollback: could not save local metadata for slot="));
          Serial.println(enrolledSlots[index]);
      rollbackEnrollment(index + 1);
      enrollmentInProgress = false;
      clearDeviceWorkflow();
      return false;
    }
    authorizedSlots[enrolledSlots[index]] = true;
    setDeviceWorkflow(DeviceWorkflow::ENROLLING, "FINGER SAVED", String(index + 1) + "/3 NEXT");
    const uint32_t progressShownAt = millis();
    while (millis() - progressShownAt < 1200) {
      serviceDuringEnrollment();
      delay(20);
    }
  }
  slot = enrolledSlots[0];
  if (role == "ADMIN" && adminSlot() == 0) {
    adminSlotWriteAttempted = true;
    bool adminSlotsSaved = setAdminSlot(enrolledSlots[0]);
    for (uint8_t index = 0; index < 3; index++) {
      adminSlotsSaved = devicePreferences.putUShort((String("admin_slot_") + index).c_str(), enrolledSlots[index]) > 0
                        && adminSlotsSaved;
    }
    if (!adminSlotsSaved) {
      Serial.println(F("Enrollment rollback: could not save admin fingerprint slot mapping."));
      devicePreferences.remove("admin_slot");
      for (uint8_t index = 0; index < 3; index++) devicePreferences.remove((String("admin_slot_") + index).c_str());
      rollbackEnrollment(3);
      enrollmentInProgress = false;
      clearDeviceWorkflow();
      return false;
    }
  }
  lastEnrollmentSlotCount = 3;
  for (uint8_t index = 0; index < 3; index++) lastEnrollmentSlots[index] = enrolledSlots[index];
  lastEnrollmentSlot = slot;
  hasTemplates = true;
  Serial.println(F("Fingerprint enrollment saved locally; template backup will sync when connected."));
  enrollmentInProgress = false;
  clearDeviceWorkflow();
  return true;
}

bool fingerprintMatch(String &rejectionReason) {
  rejectionReason = "";
  if (!fingerprintReady) return false;
  const uint8_t imageResult = fingerprint.getImage();
  if (imageResult != FINGERPRINT_OK) return false;
  activeEmployeeId = "";
  activeEmployeeName = "";
  Serial.println(F("Fingerprint captured."));
  showLcdMomentary("FINGER DETECTED", "VERIFYING...");
  if (fingerprint.image2Tz() != FINGERPRINT_OK) {
    Serial.println(F("Fingerprint conversion failed."));
    showLcdMomentary("FINGERPRINT ERR", "TRY AGAIN");
    rejectionReason = "Access denied: fingerprint could not be verified";
    return false;
  }
  if (fingerprint.fingerSearch() != FINGERPRINT_OK) {
    Serial.println(F("Fingerprint not recognized."));
    showLcdMomentary("ACCESS DENIED", "NOT REGISTERED");
    rejectionReason = "Access denied: fingerprint not registered";
    return false;
  }
  activeEmployeeName = slotName(fingerprint.fingerID);
  if (activeEmployeeName.length() == 0) activeEmployeeName = "Unknown user";
  activeEmployeeId = slotEmployeeId(fingerprint.fingerID);
  if (metadataRestorePending
      && (activeEmployeeName == "Unknown user" || activeEmployeeId.length() == 0)) {
    rejectionReason = "Access denied: fingerprint records are still syncing";
    return false;
  }
  if (!slotIsActive(fingerprint.fingerID)) {
    rejectionReason = "Access denied: fingerprint is inactive";
    return false;
  }
  if (lockMode == LockMode::GUEST && !guestAccessActive(time(nullptr))) {
    rejectionReason = "Access denied: guest access is not active";
    return false;
  }
  if (lockMode == LockMode::ADMIN && !isAdminSlot(fingerprint.fingerID)) {
    rejectionReason = "Access denied: administrator fingerprint required";
    return false;
  }
  if ((lockMode == LockMode::LOCK || lockMode == LockMode::AUTHORIZED)
      && !authorizedSlots[fingerprint.fingerID]) {
    rejectionReason = "Access denied: fingerprint is not authorized";
    return false;
  }
  return true;
}

void monitorFingerprint() {
  static uint32_t cooldownUntil = 0;
  if (!fingerprintReady) {
    if (millis() - lastFingerprintProbeAt < 5000) return;
    lastFingerprintProbeAt = millis();
    fingerprintReady = fingerprint.verifyPassword();
    if (!fingerprintReady) {
      showLcdMomentary("FINGERPRINT OFF", "CHECK WIRING");
      return;
    }
    fingerprint.getTemplateCount();
    hasTemplates = fingerprint.templateCount > 0;
    uint16_t knownFingerprintSlots = 0;
    for (uint16_t slot = 1; slot < 128; slot++) {
      if (fingerprintNames.isKey(String(slot).c_str())) knownFingerprintSlots++;
    }
    metadataRestorePending = devicePreferences.getBool("restore_pending", false)
        || fingerprint.templateCount != knownFingerprintSlots;
    Serial.print(F("Fingerprint detected; templates: "));
    Serial.println(fingerprint.templateCount);
    showLcdMomentary("FINGERPRINT OK", hasTemplates ? "READY" : "NO TEMPLATES");
  }
  if (millis() < cooldownUntil) return;
  String rejectionReason;
  if (fingerprintMatch(rejectionReason)) {
    cooldownUntil = millis() + 2500;
    if (!lockController.requestUnlock()) {
      showLcdMomentary("ACCESS DENIED", "MODE BLOCKED");
      queueNewEvent("fingerprint", "Access denied: unlock request failed", activeEmployeeId, false);
    } else {
      unlockStartedAt = millis();
      accessEventSent = false;
      showLcdMomentary("ACCESS GRANTED", fitLcdLine(activeEmployeeName));
    }
  } else if (rejectionReason.length() > 0) {
    cooldownUntil = millis() + 2500;
    showLcdMomentary("ACCESS DENIED", "CHECK ACCESS LOG");
    queueNewEvent("fingerprint", rejectionReason, activeEmployeeId, false);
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
  const bool clockReady = nowEpoch >= 1700000000;
  const bool scheduledGuestEnded = guestScheduleActive && clockReady && nowEpoch >= guestEndEpoch;
  const bool timedGuestEnded = (guestUntilEpoch > 0 && clockReady && nowEpoch >= guestUntilEpoch)
                               || (guestUntilMillis > 0 && (int32_t)(millis() - guestUntilMillis) >= 0);
  if (lockMode == LockMode::GUEST && (scheduledGuestEnded || timedGuestEnded)) {
    lockController.requestLock();
    lockMode = LockMode::AUTHORIZED;
    saveDeviceMode(lockMode);
    clearGuestAccessPolicy();
    showLcdMomentary("GUEST ENDED", "AUTHORIZED");
    queueNewEvent("dashboard_command", "Guest window ended");
  }
  if (lockMode == LockMode::GUEST) {
    if (guestAccessActive(nowEpoch) && lockController.state() == LockState::LOCKED) {
      lockController.requestUnlock();
    } else if (!guestAccessActive(nowEpoch) && lockController.state() == LockState::UNLOCKED) {
      lockController.requestLock();
    }
  }
    if (lockController.state() == LockState::UNLOCKED &&
      (lockMode == LockMode::LOCK || lockMode == LockMode::AUTHORIZED) &&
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
    Serial.print(F("Fingerprint not detected. Check DY50 power and UART RX/TX pins "));
    Serial.print(DoorLockConfig::FINGERPRINT_RX_PIN);
    Serial.print('/');
    Serial.print(DoorLockConfig::FINGERPRINT_TX_PIN);
    Serial.print(F(" (crossed), baud "));
    Serial.println(DoorLockConfig::FINGERPRINT_BAUD);
  }
  fingerprintNames.begin("finger_names", false);
  fingerprintRoles.begin("finger_roles", false);
  fingerprintIds.begin("finger_ids", false);
  fingerprintActive.begin("finger_active", false);
  uint16_t knownFingerprintSlots = 0;
  for (uint16_t slot = 1; slot < 128; slot++) {
    if (fingerprintNames.isKey(String(slot).c_str())) knownFingerprintSlots++;
  }
  metadataRestorePending = fingerprintReady
      && (devicePreferences.getBool("restore_pending", false) || fingerprint.templateCount != knownFingerprintSlots);
  Serial.print(F("FP recovery check: sensor_ready=")); Serial.print(fingerprintReady ? F("yes") : F("no"));
  Serial.print(F(" sensor_templates=")); Serial.print(fingerprint.templateCount);
  Serial.print(F(" local_slots=")); Serial.print(knownFingerprintSlots);
  Serial.print(F(" restore_pending=")); Serial.println(metadataRestorePending ? F("yes") : F("no"));
  if (metadataRestorePending) showProductionNotice("RESTORING USERS", "WAIT FOR SYNC");
  loadWifiCredentials();
  loadDeviceMode();
  const bool hasSavedAllowlist = devicePreferences.getBool("allowlist_set", false);
  for (uint16_t slot = 1; slot < 128; slot++) {
    const String slotKey = String(slot);
    authorizedSlots[slot] = hasSavedAllowlist
        ? devicePreferences.getBool((String("allow_") + slot).c_str(), false)
        : fingerprintActive.getBool(slotKey.c_str(), false);
  }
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
  if (!mqtt.setBufferSize(MQTT_MAX_PACKET_SIZE)) {
    Serial.println(F("MQTT: failed to allocate 2048-byte packet buffer."));
  } else {
    Serial.print(F("MQTT: packet buffer configured, bytes="));
    Serial.println(mqtt.getBufferSize());
  }
  mqtt.setServer(DoorLockConfig::MQTT_HOST, DoorLockConfig::MQTT_PORT);
  mqtt.setSocketTimeout(DoorLockConfig::MQTT_SOCKET_TIMEOUT_S);
  mqtt.setCallback(mqttCallback);
  if (fingerprintBackupTransportSecure()) {
    Serial.println(F("FP backup transport: certificate-verified MQTT enabled"));
  } else if (DoorLockConfig::MQTT_TLS_INSECURE) {
    Serial.println(F("FP backup disabled: MQTT_TLS_INSECURE must be false"));
  } else {
    Serial.println(F("FP backup disabled: MQTT_CA_CERT is empty"));
  }
  lastDisplayedWifiStatus = -1;
  maintainWifi();
  showLcdMomentary("STARTING", lockStateName(lockController.state()));
  Serial.println(F("ESP32 door-lock controller ready."));
}

void loop() {
  maintainLockAndCommunication();
}

void maintainLockAndCommunication() {
  monitorLock();
  maintainGsm();
  monitorFingerprint();
  maintainWifi();
  maintainMqtt();
  updateIdleDisplay();
  if (millis() - lastHeartbeat >= DoorLockConfig::HEARTBEAT_INTERVAL_MS) {
    lastHeartbeat = millis();
    publishStatus();
  }
}