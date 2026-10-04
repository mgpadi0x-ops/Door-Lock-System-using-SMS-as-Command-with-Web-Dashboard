#pragma once

#include <Arduino.h>


namespace DoorLockConfig {

constexpr char DEVICE_ID[] = "front-door";
constexpr char MQTT_TOPIC_PREFIX[] = "devices";

// PINOUT
constexpr int FINGERPRINT_RX_PIN = 33;
constexpr int FINGERPRINT_TX_PIN = 32;
constexpr int GSM_RX_PIN = 16;
constexpr int GSM_TX_PIN = 17;
constexpr int SERVO_PIN = 25;

constexpr uint8_t LCD_ADDRESS = 0x27;
constexpr uint8_t LCD_COLUMNS = 16;
constexpr uint8_t LCD_ROWS = 2; 
constexpr uint32_t FINGERPRINT_BAUD = 57600;

constexpr uint32_t GSM_BAUD = 9600;

constexpr uint32_t GSM_POWER_ON_SETTLE_MS = 4000;
constexpr uint32_t GSM_COMMAND_TIMEOUT_MS = 1500;   // max wait for a single AT command's reply
constexpr uint32_t GSM_RETRY_INTERVAL_MS = 5000;    // gap between setup attempts while not ready
constexpr bool GSM_DEBUG_ENABLED = true;

constexpr int SERVO_LOCKED_ANGLE = 95;
constexpr int SERVO_UNLOCKED_ANGLE = 10;
constexpr uint32_t LOCK_MOVE_TIME_MS = 1800;
constexpr uint32_t UNLOCK_MOVE_TIME_MS = 1800;
constexpr uint32_t ACCESS_UNLOCK_HOLD_MS = 5000;
constexpr uint32_t HEARTBEAT_INTERVAL_MS = 30000;
constexpr uint32_t MQTT_RETRY_INTERVAL_MS = 10000;

constexpr uint32_t MQTT_TLS_TIMEOUT_MS = 1000;
constexpr uint32_t MQTT_SOCKET_TIMEOUT_S = 5;

// SERVO TEST during Start up
constexpr bool SERVO_STARTUP_TEST_ENABLED = false;
constexpr uint32_t SERVO_STARTUP_TEST_SETTLE_MS = 600;

// DISPLAY LCD
constexpr char IDLE_MARQUEE_TEXT[] = "WELCOME TO CFCST MALIDEGAO ADMIN OFFICE";
constexpr uint32_t MARQUEE_SCROLL_INTERVAL_MS = 300;
constexpr uint32_t IDLE_STATUS_ROTATE_INTERVAL_MS = 2500;
constexpr uint32_t IDLE_STATUS_BLINK_INTERVAL_MS = 500;
constexpr uint32_t LCD_TRANSIENT_HOLD_MS = 3500;

// Lagay mo dito WIFI mo
constexpr char WIFI_SSID[] = "";
constexpr char WIFI_PASSWORD[] = "";

// MQTT Credentials
constexpr char MQTT_HOST[] = "ebdbd93ee71e4cb9b15114e3939beb01.s1.eu.hivemq.cloud";
constexpr uint16_t MQTT_PORT = 8883;
constexpr char MQTT_USERNAME[] = "hivemq.webclient.1787960273407";
constexpr char MQTT_PASSWORD[] = "hk&NOMDLftwhnXJF!pYZKdIjZ$bsvRFG";
constexpr char MQTT_CA_CERT[] = "";
constexpr bool MQTT_TLS_INSECURE = true;
}  
