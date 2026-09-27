<?php
// lib/mqtt.php
//
// One-shot MQTT publish used by API routes that need to send a command to
// a device (mode changes, on-demand status refresh). Connects, publishes
// one message, disconnects — a PHP web request can't hold a persistent
// connection open the way the always-running mqtt_listener.php process
// does (Apache tears the PHP process down as soon as the response is
// sent), so a short-lived connection per call is the standard pattern.
//
// Requires `composer require php-mqtt/client` to have been run (see
// README-XAMPP.md). If the vendor/ folder doesn't exist yet, or the
// broker isn't reachable, this fails quietly and logs a warning —
// matching the original Node backend's behavior of not blocking
// dashboard actions on the MQTT broker being up.

function mqtt_publish_command(string $deviceId, array $command, bool $retain = false): bool {
    $autoload = __DIR__ . '/../vendor/autoload.php';
    if (!is_file($autoload)) {
        error_log('[mqtt] vendor/autoload.php not found — run "composer require php-mqtt/client" to enable device commands.');
        return false;
    }
    require_once $autoload;

    $prefix = env('MQTT_TOPIC_PREFIX', 'devices');
    $topic = "{$prefix}/{$deviceId}/commands";

    try {
        $client = mqtt_build_client('door-lock-web-' . bin2hex(random_bytes(4)));
        $client->connect(mqtt_build_connection_settings(), true);
        $client->publish($topic, json_encode($command), 1, $retain);
        $client->disconnect();
        return true;
    } catch (\Throwable $e) {
        error_log('[mqtt] publish failed: ' . $e->getMessage());
        return false;
    }
}

function mqtt_build_client(string $clientId): \PhpMqtt\Client\MqttClient {
    [$host, $port] = mqtt_resolve_host_port();
    return new \PhpMqtt\Client\MqttClient($host, $port, $clientId);
}

function mqtt_resolve_host_port(): array {
    $host = trim((string) env('MQTT_HOST', ''));
    $port = (int) env('MQTT_PORT', 8883);
    if ($host === '') {
        $brokerUrl = trim((string) env('MQTT_BROKER_URL', ''));
        if ($brokerUrl !== '') {
            // parse_url() treats a bare hostname as a path unless it has a
            // scheme, which previously caused HiveMQ Cloud connections to
            // silently fall back to localhost.
            $parts = parse_url(
                preg_match('/^[a-z][a-z0-9+.-]*:\/\//i', $brokerUrl)
                    ? $brokerUrl
                    : 'mqtt://' . $brokerUrl
            );
            $host = trim((string) ($parts['host'] ?? ''));
            $port = (int) ($parts['port'] ?? $port);
        }
    }
    if ($host === '') {
        throw new RuntimeException('MQTT_HOST or MQTT_BROKER_URL is not configured. The production broker must be set explicitly.');
    }
    return [$host, $port];
}

function mqtt_build_connection_settings(): \PhpMqtt\Client\ConnectionSettings {
    $useTls = filter_var(env('MQTT_USE_TLS', 'true'), FILTER_VALIDATE_BOOLEAN);
    $settings = (new \PhpMqtt\Client\ConnectionSettings())
        ->setUseTls($useTls)
        ->setConnectTimeout(10);

    if (!$useTls) {
        if (env('MQTT_USERNAME')) {
            $settings = $settings
                ->setUsername(env('MQTT_USERNAME'))
                ->setPassword(env('MQTT_PASSWORD'));
        }
        return $settings;
    }

    $settings = $settings->setTlsVerifyPeer(true);

    $ca = env('MQTT_CA_CERT_PATH');
    if ($ca) {
        $settings = $settings->setTlsCertificateAuthorityFile($ca);
    }

    $certPath = env('MQTT_CLIENT_CERT_PATH');
    $keyPath = env('MQTT_CLIENT_KEY_PATH');
    if ($certPath && $keyPath) {
        $settings = $settings
            ->setTlsClientCertificateFile($certPath)
            ->setTlsClientCertificateKeyFile($keyPath);
    } elseif (env('MQTT_USERNAME')) {
        $settings = $settings
            ->setUsername(env('MQTT_USERNAME'))
            ->setPassword(env('MQTT_PASSWORD'));
    }

    return $settings;
}
