#pragma once

#include <Arduino.h>

// Hardware and deployment configuration for the ESP32 door lock.
// Keep credentials private and replace these placeholders before flashing.
namespace DoorLockConfig {

constexpr char DEVICE_ID[] = "front-door";
constexpr char MQTT_TOPIC_PREFIX[] = "devices";

constexpr int FINGERPRINT_RX_PIN = 33;
constexpr int FINGERPRINT_TX_PIN = 32;
constexpr int GSM_RX_PIN = 16;
constexpr int GSM_TX_PIN = 17;
constexpr int SERVO_PIN = 25;

constexpr uint8_t LCD_ADDRESS = 0x27;
constexpr uint8_t LCD_COLUMNS = 16;
constexpr uint8_t LCD_ROWS = 2; 
constexpr uint32_t FINGERPRINT_BAUD = 57600;
// Fixed GSM UART rate. Independently verified reliable with simple test code
// at this rate, so the module is assumed to already be at (or settable to)
// this baud -- no runtime multi-rate cycling/AT+IPR reconfiguration is done
// anymore (that complexity was itself causing multi-second main-loop
// freezes; see the comment above maintainGsm() in dLockCode.ino).
constexpr uint32_t GSM_BAUD = 9600;

// GSM (SIM900A) handshake tuning. The module needs a few seconds after
// power-up before it reliably answers AT commands (its own boot sequence
// prints unsolicited lines like RDY/+CFUN:/+CPIN:/Call Ready first).
// maintainGsm() is a non-blocking state machine driven by these constants --
// every step below is bounded and returns control to loop() immediately, so
// GSM never stalls fingerprint/Wi-Fi/MQTT handling.
constexpr uint32_t GSM_POWER_ON_SETTLE_MS = 4000;
constexpr uint32_t GSM_COMMAND_TIMEOUT_MS = 1500;   // max wait for a single AT command's reply
constexpr uint32_t GSM_RETRY_INTERVAL_MS = 5000;    // gap between setup attempts while not ready
constexpr bool GSM_DEBUG_ENABLED = true;

// If the servo does not move at all (no movement during startup test or
// lock/unlock), check the Serial log first for "SERVO ATTACH FAILED" /
// "SERVO RE-ATTACH FAILED" — that means the PWM channel never allocated and
// every write() is a silent no-op. If attach succeeds but it still doesn't
// move: (1) confirm the servo has its own adequately-rated 5V/6V supply,
// NOT powered from the ESP32 3.3V/5V pin (undervoltage causes the servo to
// simply not respond), (2) confirm SERVO_PIN is wired to the servo signal
// line, (3) confirm ground is shared between the servo supply and the
// ESP32.
constexpr int SERVO_LOCKED_ANGLE = 95;
constexpr int SERVO_UNLOCKED_ANGLE = 10;
constexpr uint32_t LOCK_MOVE_TIME_MS = 1800;
constexpr uint32_t UNLOCK_MOVE_TIME_MS = 1800;
constexpr uint32_t ACCESS_UNLOCK_HOLD_MS = 5000;
constexpr uint32_t HEARTBEAT_INTERVAL_MS = 30000;
constexpr uint32_t MQTT_RETRY_INTERVAL_MS = 10000;
// Bounds how long a single mqtt.connect() attempt may block the main loop.
// WiFiClientSecure defaults to a 30s connect / 120s TLS handshake timeout,
// which froze the idle-screen marquee for up to 2 minutes per retry whenever
// the broker was slow/unreachable. Keep these short since a failed attempt
// just gets retried on the next MQTT_RETRY_INTERVAL_MS cycle anyway.
constexpr uint32_t MQTT_TLS_TIMEOUT_MS = 1000;
constexpr uint32_t MQTT_SOCKET_TIMEOUT_S = 5;

// Startup servo self-test: sweeps unlocked -> locked once at boot so an
// installer can visually confirm the servo is alive and wired correctly
// before relying on the limit switch for real lock/unlock confirmation.
// This is a diagnostic rotation only; LockController::begin() still reads
// the limit switch afterward to determine the actual starting lock state.
constexpr bool SERVO_STARTUP_TEST_ENABLED = true;
constexpr uint32_t SERVO_STARTUP_TEST_SETTLE_MS = 600;

// Idle-screen behavior: a right-to-left marquee on line 1 and a rotating,
// flashing "needs attention" message on line 2 (e.g. WIFI NOT SET, GSM NOT
// READY). Transient action messages (enroll prompts, access results, faults)
// interrupt the idle screen and it resumes automatically after the hold time.
constexpr char IDLE_MARQUEE_TEXT[] = "WELCOME TO CFCST MALIDEGAO ADMIN OFFICE";
constexpr uint32_t MARQUEE_SCROLL_INTERVAL_MS = 300;
constexpr uint32_t IDLE_STATUS_ROTATE_INTERVAL_MS = 2500;
constexpr uint32_t IDLE_STATUS_BLINK_INTERVAL_MS = 500;
constexpr uint32_t LCD_TRANSIENT_HOLD_MS = 3500;

// Manually set the default Wi-Fi network here. This is what the device
// connects to out of the box / after a factory reset. It is only used the
// very first time (or after RESETWIFI) — once a user sends SETWIFI via SMS,
// that value is saved to flash and takes over permanently until replaced or
// reset again.
constexpr char WIFI_SSID[] = "Test_Virus";
constexpr char WIFI_PASSWORD[] = "p4L0@dKA";
constexpr char MQTT_HOST[] = "91200d2338f94288aeaa5fdce4bbbf6e.s1.eu.hivemq.cloud";
constexpr uint16_t MQTT_PORT = 8883;
constexpr char MQTT_USERNAME[] = "hivemq.webclient.1787960273407";
constexpr char MQTT_PASSWORD[] = "hk&NOMDLftwhnXJF!pYZKdIjZ$bsvRFG";
constexpr char MQTT_CA_CERT[] = "";
constexpr bool MQTT_TLS_INSECURE = true;
}  // namespace DoorLockConfig
