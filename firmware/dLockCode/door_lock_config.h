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

constexpr uint32_t MQTT_TLS_TIMEOUT_MS = 10000;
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
constexpr char MQTT_USERNAME[] = "hivemq.webclient.************";
constexpr char MQTT_PASSWORD[] = "***********************";
constexpr char MQTT_CA_CERT[] = R"EOF(
-----BEGIN CERTIFICATE-----
MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw
TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh
cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4
WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu
ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY
MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc
h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+
0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U
A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW
T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH
B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC
B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv
KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn
OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn
jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw
qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI
rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV
HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq
hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL
ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ
3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK
NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5
ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur
TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC
jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc
oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq
4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA
mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d
emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=
-----END CERTIFICATE-----
)EOF";
constexpr bool MQTT_TLS_INSECURE = false;
}  
