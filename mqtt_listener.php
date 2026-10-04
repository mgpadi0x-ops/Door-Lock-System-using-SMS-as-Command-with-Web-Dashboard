<?php
// mqtt_listener.php
//
// Standalone, always-running process that maintains the MQTT connection
// to the door lock device(s) and writes their events into MySQL. This is
// the PHP equivalent of config/mqtt.js's role in the Node version — it
// can't run "inside" Apache/XAMPP, because Apache tears a PHP process
// down as soon as it has sent a response, and this needs to stay
// connected continuously.
//
// Run it with:
//   php mqtt_listener.php
//
// ...and leave that terminal window open for as long as you want the
// device connection live. The web dashboard works fine without this
// running — login, employee/admin management, and viewing past logs are
// all unaffected. Only live device sync (new access-log/sms-log rows,
// device status updates) and outgoing commands stop.
//
// For a real deployment, run this under something that restarts it if it
// crashes and keeps it running in the background — e.g. NSSM
// (https://nssm.cc/) to install it as a Windows service, or Task
// Scheduler with "restart on failure".

require_once __DIR__ . '/config.php';

if (!function_exists('env')) {
    function env(string $key, $default = null) {
        $value = getenv($key);
        return ($value === false || $value === '') ? $default : $value;
    }
}

if (!function_exists('now_utc')) {
    function now_utc(): string {
        return gmdate('Y-m-d H:i:s');
    }
}

if (!function_exists('get_db')) {
    function get_db(): PDO {
        static $pdo = null;

        if (!empty($GLOBALS['_pdo_reset'])) {
            $pdo = null;
            unset($GLOBALS['_pdo_reset']);
        }

        if ($pdo instanceof PDO) {
            try {
                $pdo->query('SELECT 1');
                return $pdo;
            } catch (\Throwable $e) {
                fwrite(STDERR, "[db] Connection lost, reconnecting...\n");
                $pdo = null;
            }
        }

        $dsn = sprintf(
            'mysql:host=%s;port=%s;dbname=%s;charset=utf8mb4',
            env('DB_HOST', 'localhost'),
            env('DB_PORT', '3306'),
            env('DB_NAME', '')
        );
        $pdo = new PDO($dsn, env('DB_USER', ''), env('DB_PASS', ''), [
            PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
            PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
            PDO::ATTR_EMULATE_PREPARES => false,
            PDO::ATTR_TIMEOUT => 10,
        ]);
        if (function_exists('seed_first_admin_if_needed')) {
            seed_first_admin_if_needed($pdo);
        }
        fwrite(STDERR, "[db] Connected to database\n");
        return $pdo;
    }
}

if (!function_exists('reset_db_connection')) {
    function reset_db_connection(): void {
        $GLOBALS['_pdo_reset'] = true;
    }
}

if (!function_exists('refresh_db_if_needed')) {
    function refresh_db_if_needed(PDO &$pdo): void {
        try {
            if ($pdo instanceof PDO) {
                $pdo->query('SELECT 1');
                return;
            }
        } catch (\Throwable $e) {
            // fall through to reconnect
        }

        $pdo = get_db();
    }
}

$autoload = __DIR__ . '/vendor/autoload.php';
if (!is_file($autoload)) {
    fwrite(STDERR, "vendor/autoload.php not found. Run \"composer require php-mqtt/client\" in this folder first.\n");
    exit(1);
}
require $autoload;

use PhpMqtt\Client\MqttClient;
use PhpMqtt\Client\ConnectionSettings;

$prefix = env('MQTT_TOPIC_PREFIX', 'devices');
$deviceId = env('DEVICE_ID', 'front-door');

$host = trim((string) env('MQTT_HOST', ''));
$port = (int) env('MQTT_PORT', 8883);

if ($host === '') {
    $brokerUrl = trim((string) env('MQTT_BROKER_URL', ''));
    if ($brokerUrl !== '') {
        $normalized = preg_match('/^[a-z][a-z0-9+.-]*:\/\//i', $brokerUrl)
            ? $brokerUrl
            : 'mqtt://' . $brokerUrl;
        $parts = parse_url($normalized);
        $host = (string) ($parts['host'] ?? '');
        $port = (int) ($parts['port'] ?? $port);
    }
}

if ($host === '') {
    fwrite(STDERR, "[mqtt] Missing MQTT_HOST or MQTT_BROKER_URL in Railway env. Refusing to connect to localhost. Set the real broker hostname and port in the service environment.\n");
    exit(1);
}

$useTls = filter_var(env('MQTT_USE_TLS', 'true'), FILTER_VALIDATE_BOOLEAN);
$settings = (new ConnectionSettings())
    ->setUseTls($useTls)
    ->setKeepAliveInterval(60);

if ($useTls) {
    $settings = $settings->setTlsVerifyPeer(true);
}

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
}
if (env('MQTT_USERNAME')) {
    $settings = $settings
        ->setUsername(env('MQTT_USERNAME'))
        ->setPassword(env('MQTT_PASSWORD'));
}

function is_list_array(array $arr): bool {
    if ($arr === []) {
        return true;
    }
    return array_keys($arr) === range(0, count($arr) - 1);
}

function mqtt_upsert_status(PDO $pdo, string $deviceId, array $payload): void {
    $now = now_utc();
    $connectivity = (($payload['connectivity'] ?? 'online') === 'offline') ? 'offline' : 'online';
    if ($connectivity === 'offline') {
        prune_expired_device_commands($pdo, $deviceId);
    }
    $sql = "INSERT INTO device_status (device_id, lock_state, battery, mode, guest_until, guest_schedule, connectivity, last_seen, last_synced, queue_depth)
                            VALUES (:device_id, :lock_state, :battery, :mode, :guest_until, :guest_schedule, :connectivity, :now1, :now2, :queue_depth)
            ON DUPLICATE KEY UPDATE
                            lock_state = VALUES(lock_state),
              battery = VALUES(battery),
              mode = VALUES(mode),
              guest_until = VALUES(guest_until),
              guest_schedule = VALUES(guest_schedule),
              connectivity = VALUES(connectivity),
              last_seen = VALUES(last_seen),
              last_synced = VALUES(last_synced),
              queue_depth = VALUES(queue_depth)";
    $stmt = $pdo->prepare($sql);
    $stmt->execute([
        'device_id' => $deviceId,
        'lock_state' => in_array(($payload['lock_state'] ?? ''), ['LOCKED','UNLOCKED','UNKNOWN'], true) ? $payload['lock_state'] : 'UNKNOWN',
        'battery' => $payload['battery'] ?? null,
        'mode' => in_array(($payload['mode'] ?? ''), ['LOCK','UNLOCK','ADMIN','AUTHORIZED','GUEST'], true) ? $payload['mode'] : 'LOCK',
        'guest_until' => $payload['guest_until'] ?? null,
        'guest_schedule' => isset($payload['schedule']) ? json_encode($payload['schedule']) : null,
        'connectivity' => $connectivity,
        'now1' => $now,
        'now2' => $now,
        'queue_depth' => $payload['queue_depth'] ?? 0,
    ]);
    if (!empty($payload['command_id']) && in_array($payload['mode'] ?? '', ['LOCK','UNLOCK','ADMIN','AUTHORIZED','GUEST'], true)) {
        $desired = $payload['mode'];
        $stmt = $pdo->prepare("UPDATE device_commands SET status='confirmed', acknowledged_at=?
          WHERE command_id=? AND device_id=? AND status='pending' AND JSON_UNQUOTE(JSON_EXTRACT(payload,'$.mode'))=?");
        $stmt->execute([$now, $payload['command_id'], $deviceId, $desired]);
        if ($stmt->rowCount() > 0) {
            $command = $pdo->prepare('SELECT requested_by, payload FROM device_commands WHERE command_id=? AND device_id=?');
            $command->execute([$payload['command_id'], $deviceId]);
            $commandRow = $command->fetch();
            $commandPayload = is_array($commandRow) ? json_decode($commandRow['payload'], true) : [];
            $detail = 'Dashboard command confirmed by device';
            if (is_array($commandPayload) && !empty($commandPayload['schedule'])) {
                $detail .= ' with guest schedule';
            }
            $log = $pdo->prepare(
                "INSERT INTO access_log (event_type, admin_phone, mode, detail, device_id, device_timestamp, synced_at, source, actor_type, actor_id, actor_phone)
                 VALUES ('dashboard_command', ?, ?, ?, ?, ?, ?, 'dashboard', 'admin', ?, ?)"
            );
            $log->execute([
                $commandRow['requested_by'] ?? null,
                $desired,
                $detail,
                $deviceId,
                $payload['device_timestamp'] ?? null,
                $now,
                $commandRow['requested_by'] ?? null,
                $commandRow['requested_by'] ?? null,
            ]);
        }
    }
}

function mqtt_event_exists(PDO $pdo, string $eventId): bool {
    if ($eventId === '') {
        return false;
    }

    $stmt = $pdo->prepare('SELECT 1 FROM access_log WHERE event_id = ? LIMIT 1');
    $stmt->execute([$eventId]);
    if ($stmt->fetch()) {
        return true;
    }

    $stmt = $pdo->prepare('SELECT 1 FROM sms_log WHERE event_id = ? LIMIT 1');
    $stmt->execute([$eventId]);
    return (bool) $stmt->fetch();
}

function mysql_table_columns(PDO $pdo, string $table): array {
    $stmt = $pdo->query("SHOW COLUMNS FROM `{$table}`");
    $columns = [];
    foreach ($stmt->fetchAll(PDO::FETCH_ASSOC) as $column) {
        $columns[] = $column['Field'];
    }
    return $columns;
}

function mqtt_insert_access_event(PDO $pdo, array $row): void {
    $row['synced_at'] = now_utc();
    $columns = mysql_table_columns($pdo, 'access_log');
    $select = [];
    $values = [];
    foreach (['event_id', 'event_type', 'employee_id', 'admin_phone', 'mode', 'detail', 'device_id', 'device_timestamp', 'synced_at', 'source', 'actor_type', 'actor_id', 'actor_phone'] as $field) {
        if (!in_array($field, $columns, true)) {
            continue;
        }
        $select[] = $field;
        $values[] = ':' . $field;
    }
    if (empty($select)) {
        return;
    }
    $row = array_intersect_key($row, array_flip($select));
    $sql = 'INSERT IGNORE INTO access_log (' . implode(', ', $select) . ') VALUES (' . implode(', ', $values) . ')';
    $stmt = $pdo->prepare($sql);
    $stmt->execute($row);
}

function mqtt_insert_sms_event(PDO $pdo, array $row): void {
    $row['synced_at'] = now_utc();
    $columns = mysql_table_columns($pdo, 'sms_log');
    $select = [];
    $values = [];
    foreach (['event_id', 'from_phone', 'command_raw', 'accepted', 'reason', 'device_id', 'device_timestamp', 'synced_at', 'source', 'actor_type', 'actor_id', 'actor_phone'] as $field) {
        if (!in_array($field, $columns, true)) {
            continue;
        }
        $select[] = $field;
        $values[] = ':' . $field;
    }
    if (empty($select)) {
        return;
    }
    $row = array_intersect_key($row, array_flip($select));
    $sql = 'INSERT IGNORE INTO sms_log (' . implode(', ', $select) . ') VALUES (' . implode(', ', $values) . ')';
    $stmt = $pdo->prepare($sql);
    $stmt->execute($row);
}

function prune_expired_device_commands(PDO $pdo, ?string $deviceId = null): void {
    $sql = "UPDATE device_commands
             SET status = 'failed',
                 acknowledged_at = NOW(),
                 failure_reason = 'Device timed out waiting for confirmation'
             WHERE status = 'pending'
               AND TIMESTAMPDIFF(SECOND, requested_at, NOW()) > 45";
    $params = [];
    if ($deviceId !== null) {
        $sql .= " AND device_id = ?";
        $params[] = $deviceId;
    }
    $stmt = $pdo->prepare($sql);
    $stmt->execute($params);
}

function mqtt_handle_event(PDO $pdo, MqttClient $mqtt, string $prefix, string $deviceId, array $payload): void {
    prune_expired_device_commands($pdo);
    $eventId = $payload['event_id'] ?? null;
    $eventType = $payload['event_type'] ?? null;
    if (!$eventId || !$eventType) {
        fwrite(STDERR, "[mqtt] Dropped malformed event (missing event_id/event_type) from {$deviceId}\n");
        return;
    }

    if (mqtt_event_exists($pdo, (string) $eventId)) {
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    // Command acknowledgements are idempotent and never claim physical success
    // until the device reports the resulting lock state in a status message.
    $commandId = $payload['command_id'] ?? null;
    if ($commandId && in_array($eventType, ['command_ack', 'command_applied', 'command_failed'], true)) {
        $status = $eventType === 'command_failed' ? 'failed' : 'confirmed';
        $stmt = $pdo->prepare("UPDATE device_commands SET status=?, acknowledged_at=?, failure_reason=?
          WHERE command_id=? AND device_id=? AND status='pending'");
        $stmt->execute([$status, now_utc(), $payload['reason'] ?? null, $commandId, $deviceId]);
        if ($status === 'confirmed') {
            $command = $pdo->prepare('SELECT command_code, payload FROM device_commands WHERE command_id=? AND device_id=?');
            $command->execute([$commandId, $deviceId]);
            $commandRow = $command->fetch();
            if ($commandRow && $commandRow['command_code'] === 'DELETE_USER') {
                $deletePayload = json_decode($commandRow['payload'], true);
                if (!empty($deletePayload['employee_id'])) {
                    $pdo->prepare('DELETE FROM employees WHERE id=?')->execute([$deletePayload['employee_id']]);
                }
            }
            if ($commandRow && $commandRow['command_code'] === 'UPDATE_USER') {
                $updatePayload = json_decode($commandRow['payload'], true);
                if (!empty($updatePayload['employee_id'])) {
                    $pdo->prepare('UPDATE employees SET name=?, role=?, status=? WHERE id=?')->execute([
                        $updatePayload['name'] ?? '',
                        $updatePayload['role'] ?? 'AUTHORIZED',
                        !empty($updatePayload['active']) ? 'active' : 'inactive',
                        $updatePayload['employee_id'],
                    ]);
                }
            }
        }
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    if (in_array($eventType, ['enrollment_success', 'fingerprint_enrolled'], true)) {
        $employeeId = $payload['employee_id'] ?? $payload['emp_id'] ?? null;
        $name = trim((string) ($payload['name'] ?? ''));
        if (!$employeeId || $name === '' || !complete_enrollment($pdo, (string) $employeeId, $payload)) {
            throw new RuntimeException('Enrollment result is incomplete or could not be persisted');
        }
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    if ($eventType === 'enrollment_failed') {
        $employeeId = $payload['employee_id'] ?? $payload['emp_id'] ?? null;
        if ($employeeId) {
            fail_enrollment($pdo, $employeeId);
        }
            $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    if ($eventType === 'sms_command') {
        mqtt_insert_sms_event($pdo, [
            'event_id' => $eventId,
            'from_phone' => $payload['from_phone'] ?? null,
            'command_raw' => $payload['command_raw'] ?? '',
            'accepted' => !empty($payload['accepted']) ? 1 : 0,
            'reason' => $payload['reason'] ?? null,
            'device_id' => $deviceId,
            'device_timestamp' => $payload['device_timestamp'] ?? null,
            'source' => 'device',
            'actor_type' => 'sms',
            'actor_id' => $payload['from_phone'] ?? null,
            'actor_phone' => $payload['from_phone'] ?? null,
        ]);
    } else {
        $actorPhone = $payload['admin_phone'] ?? $payload['actor_phone'] ?? $payload['from_phone'] ?? $payload['phone'] ?? null;
        $employeeId = $payload['employee_id'] ?? $payload['actor_id'] ?? null;
        $mode = $payload['mode'] ?? null;
        if (($eventType === 'fingerprint' || $eventType === 'key_override') && empty($employeeId) && !empty($payload['actor_id'])) {
            $employeeId = $payload['actor_id'];
        }
        mqtt_insert_access_event($pdo, [
            'event_id' => $eventId,
            'event_type' => $eventType,
            'employee_id' => $employeeId,
            'admin_phone' => $actorPhone,
            'mode' => $mode,
            'detail' => $payload['detail'] ?? $payload['reason'] ?? null,
            'device_id' => $deviceId,
            'device_timestamp' => $payload['device_timestamp'] ?? null,
            'source' => $payload['source'] ?? 'device',
            'actor_type' => $payload['actor_type'] ?? ($employeeId ? 'employee' : 'device'),
            'actor_id' => $payload['actor_id'] ?? $employeeId ?? $deviceId,
            'actor_phone' => $actorPhone,
        ]);
    }

    // Acknowledge so the device can drop it from its offline-replay queue.
    $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
}

$pdo = get_db();
$clientId = env('MQTT_CLIENT_ID', 'door-lock-backend');
$reconnectDelay = max(1, (int) env('MQTT_RECONNECT_DELAY', 5));

while (true) {
    $mqtt = new MqttClient($host, $port, $clientId);

    try {
        echo "[mqtt] Connecting to {$host}:{$port} (tls=" . ($useTls ? 'true' : 'false') . ") ...\n";
        $mqtt->connect($settings, true);
        echo "[mqtt] Connected. Listening on {$prefix}/{$deviceId}/status and {$prefix}/{$deviceId}/events ...\n";

        $mqtt->subscribe("{$prefix}/{$deviceId}/status", function (string $topic, string $message) use (&$pdo, $deviceId) {
            refresh_db_if_needed($pdo);
            $payload = json_decode($message, true);
            if (!is_array($payload)) {
                fwrite(STDERR, "[mqtt] Ignored non-JSON message on {$topic}\n");
                return;
            }
            try {
                mqtt_upsert_status($pdo, $deviceId, $payload);
            } catch (\Throwable $e) {
                $errorMsg = $e->getMessage();
                if (strpos($errorMsg, '2006') !== false || strpos($errorMsg, 'gone away') !== false || strpos($errorMsg, 'MySQL server has gone away') !== false) {
                    reset_db_connection();
                    $pdo = get_db();
                    fwrite(STDERR, "[mqtt] Database connection lost on {$topic}, reconnected and will continue\n");
                } else {
                    fwrite(STDERR, "[mqtt] Failed to store status from {$topic}: {$errorMsg}\n");
                }
            }
        }, 1);

        $mqtt->subscribe("{$prefix}/{$deviceId}/events", function (string $topic, string $message) use (&$pdo, $mqtt, $prefix, $deviceId) {
            refresh_db_if_needed($pdo);
            $payload = json_decode($message, true);
            if (!is_array($payload)) {
                fwrite(STDERR, "[mqtt] Ignored non-JSON message on {$topic}\n");
                return;
            }
            // A device may publish a single event object or a batch array.
            $events = is_list_array($payload) ? $payload : [$payload];
            foreach ($events as $evt) {
                if (!is_array($evt)) {
                    continue;
                }
                try {
                    mqtt_handle_event($pdo, $mqtt, $prefix, $deviceId, $evt);
                } catch (\Throwable $e) {
                    $errorMsg = $e->getMessage();
                    if (strpos($errorMsg, '2006') !== false || strpos($errorMsg, 'gone away') !== false || strpos($errorMsg, 'MySQL server has gone away') !== false) {
                        reset_db_connection();
                        $pdo = get_db();
                        fwrite(STDERR, "[mqtt] Database connection lost on {$topic}, reconnected and will continue\n");
                    } else {
                        fwrite(STDERR, "[mqtt] Failed to store event from {$topic}: {$errorMsg}\n");
                    }
                }
            }
        }, 1);

        $mqtt->loop(true);
        $mqtt->disconnect();
        echo "[mqtt] Disconnected cleanly. Reconnecting in {$reconnectDelay}s ...\n";
    } catch (\Throwable $e) {
        fwrite(STDERR, "[mqtt] Connection lost: {$e->getMessage()}\n");
        if ($mqtt->isConnected()) {
            try {
                $mqtt->disconnect();
            } catch (\Throwable $disconnectError) {
                fwrite(STDERR, "[mqtt] Failed to close the MQTT connection: {$disconnectError->getMessage()}\n");
            }
        }
        fwrite(STDERR, "[mqtt] Retrying in {$reconnectDelay}s ...\n");
    }

    sleep($reconnectDelay);
}
