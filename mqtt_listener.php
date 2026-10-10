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
require_once __DIR__ . '/lib/enrollment.php';
require_once __DIR__ . '/lib/fingerprint_templates.php';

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

function worker_log(string $level, string $event, array $context = []): void {
    $entry = [
        'level' => $level,
        'service' => 'mqtt-worker',
        'event' => $event,
    ] + $context;
    fwrite(STDOUT, json_encode($entry, JSON_UNESCAPED_SLASHES | JSON_PARTIAL_OUTPUT_ON_ERROR) . PHP_EOL);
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
    function refresh_db_if_needed(?PDO &$pdo): bool {
        static $nextCheckAt = 0.0;
        static $nextRetryAt = 0.0;
        static $retryDelay = 5;
        static $hasConnectedBefore = false;
        $now = microtime(true);

        if ($pdo instanceof PDO && $now < $nextCheckAt) return true;
        if ($pdo instanceof PDO) {
            try {
                $pdo->query('SELECT 1');
                $nextCheckAt = $now + 15;
                return true;
            } catch (\Throwable $e) {
                worker_log('warning', 'database_connection_lost', ['error' => $e->getMessage()]);
                reset_db_connection();
                $pdo = null;
            }
        }

        if ($now < $nextRetryAt) return false;
        try {
            reset_db_connection();
            $pdo = get_db();
            $nextCheckAt = microtime(true) + 15;
            $nextRetryAt = 0.0;
            $retryDelay = 5;
            worker_log('info', $hasConnectedBefore ? 'database_reconnected' : 'database_connected');
            $hasConnectedBefore = true;
            return true;
        } catch (\Throwable $e) {
            reset_db_connection();
            $pdo = null;
            $nextRetryAt = $now + $retryDelay;
            worker_log('error', 'database_connect_failed', [
                'retry_in_seconds' => $retryDelay,
                'error' => $e->getMessage(),
            ]);
            $retryDelay = min($retryDelay * 2, 60);
            return false;
        }
    }
}

$autoload = __DIR__ . '/vendor/autoload.php';
if (!is_file($autoload)) {
    worker_log('critical', 'mqtt_dependency_missing');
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
    worker_log('critical', 'mqtt_host_missing');
    exit(1);
}

$useTls = filter_var(env('MQTT_USE_TLS', 'true'), FILTER_VALIDATE_BOOLEAN);
$settings = (new ConnectionSettings())
    ->setUseTls($useTls)
    ->setConnectTimeout(10)
    ->setSocketTimeout(10)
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

function worker_log_device_connectivity(PDO $pdo, string $deviceId): void {
    static $lastReportedOnline = null;

    $stmt = $pdo->prepare('SELECT connectivity, last_seen FROM device_status WHERE device_id = ?');
    $stmt->execute([$deviceId]);
    $status = $stmt->fetch();
    if (!$status) return;

    $lastSeen = !empty($status['last_seen']) ? strtotime($status['last_seen'] . ' UTC') : false;
    $online = ($status['connectivity'] ?? '') === 'online'
        && $lastSeen !== false
        && time() - $lastSeen <= 180;
    if ($lastReportedOnline === $online) return;

    worker_log('info', $online ? 'device_online' : 'device_offline', [
        'device_id' => $deviceId,
        'last_seen' => $status['last_seen'],
        'reason' => $online ? 'fresh_status' : 'status_stale_or_offline',
    ]);
    $lastReportedOnline = $online;
}

function mqtt_upsert_status(PDO $pdo, string $deviceId, array $payload, bool $retained): void {
    $now = now_utc();
    $reportedConnectivity = (($payload['connectivity'] ?? 'online') === 'offline') ? 'offline' : 'online';
    if (!$retained && $reportedConnectivity === 'offline') {
        prune_expired_device_commands($pdo, $deviceId);
    }
    $connectivity = $retained ? 'offline' : $reportedConnectivity;
    $sql = "INSERT INTO device_status (device_id, lock_state, battery, mode, guest_until, guest_schedule, connectivity, last_seen, last_synced, queue_depth)
                            VALUES (:device_id, :lock_state, :battery, :mode, :guest_until, :guest_schedule, :connectivity, :last_seen, :now2, :queue_depth)
            ON DUPLICATE KEY UPDATE
                            lock_state = VALUES(lock_state),
              battery = VALUES(battery),
              mode = VALUES(mode),
              guest_until = VALUES(guest_until),
              guest_schedule = VALUES(guest_schedule),
              connectivity = IF(VALUES(last_seen) IS NULL, connectivity, VALUES(connectivity)),
              last_seen = COALESCE(VALUES(last_seen), last_seen),
              last_synced = VALUES(last_synced),
              queue_depth = VALUES(queue_depth)";
    $stmt = $pdo->prepare($sql);
    $stmt->execute([
        'device_id' => $deviceId,
        'lock_state' => in_array(($payload['lock_state'] ?? ''), ['LOCKED','UNLOCKED','LOCK_REQUESTED','UNLOCK_REQUESTED','FAULT','UNKNOWN'], true) ? $payload['lock_state'] : 'UNKNOWN',
        'battery' => $payload['battery'] ?? null,
        'mode' => in_array(($payload['mode'] ?? ''), ['LOCK','UNLOCK','ADMIN','AUTHORIZED','GUEST'], true) ? $payload['mode'] : 'LOCK',
        'guest_until' => $payload['guest_until'] ?? null,
        'guest_schedule' => isset($payload['schedule']) ? json_encode($payload['schedule']) : null,
        'connectivity' => $connectivity,
        'last_seen' => $retained ? null : $now,
        'now2' => $now,
        'queue_depth' => $payload['queue_depth'] ?? 0,
    ]);
    // IMPORTANT: command acknowledgement and lock-state truth are separate
    // facts. A status update may reflect the hardware's current physical state,
    // but it does not establish that the command has completed successfully.
    // Command lifecycle is handled by explicit command/event acknowledgements.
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
    if ($stmt->fetch()) {
        return true;
    }

    $stmt = $pdo->prepare('SELECT 1 FROM fingerprint_template_events WHERE event_id = ? LIMIT 1');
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

function mqtt_publish_sms_policy(PDO $pdo, MqttClient $mqtt, string $prefix, string $deviceId): void {
    $phones = $pdo->query('SELECT phone FROM admins ORDER BY phone')->fetchAll(PDO::FETCH_COLUMN);
    $mqtt->publish(
        "{$prefix}/{$deviceId}/commands",
        json_encode(['type' => 'SMS_POLICY', 'phones' => $phones], JSON_THROW_ON_ERROR),
        1,
        true
    );
}

function mqtt_handle_sms_command_event(PDO $pdo, string $deviceId, array $payload): void {
    $sender = $payload['from_phone'] ?? null;
    $accepted = !empty($payload['accepted']);
    $reason = $payload['reason'] ?? null;
    $command = $payload['command_raw'] ?? '';
    mqtt_insert_sms_event($pdo, [
        'event_id' => $payload['event_id'] ?? null,
        'from_phone' => $sender,
        'command_raw' => $command,
        'accepted' => $accepted ? 1 : 0,
        'reason' => $reason,
        'device_id' => $deviceId,
        'device_timestamp' => $payload['device_timestamp'] ?? null,
        'source' => 'device',
        'actor_type' => 'sms',
        'actor_id' => $sender,
        'actor_phone' => $sender,
    ]);

}

function prune_expired_device_commands(PDO $pdo, ?string $deviceId = null): void {
    $sql = "UPDATE device_commands
             SET status = 'timed_out',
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

function mqtt_handle_admin_enrollment_request(PDO $pdo, MqttClient $mqtt, string $prefix, string $deviceId, array $payload): void {
    prune_expired_admin_fingerprint_enrollments($pdo);
    $requestId = (string) ($payload['request_id'] ?? $payload['event_id'] ?? '');
    $senderPhone = trim((string) ($payload['sender_phone'] ?? ''));
    $requestedName = trim((string) ($payload['requested_name'] ?? ''));
    $accepted = false;
    $reason = 'NO ADMIN ADDED/EXIST: no dashboard admin matches this name';
    $employeeId = '';
    $canonicalName = '';
    $canonicalPhone = '';

    if ($requestId === '') {
        throw new RuntimeException('Admin enrollment request is missing request_id');
    }

    $stmt = $pdo->prepare('SELECT status, reason, employee_id, admin_name, admin_phone FROM admin_enrollment_requests WHERE request_id=?');
    $stmt->execute([$requestId]);
    $existingRequest = $stmt->fetch();
    if ($existingRequest) {
        $employeeId = (string) ($existingRequest['employee_id'] ?? '');
        $canonicalName = (string) $existingRequest['admin_name'];
        $normalizeName = static function (string $value): string {
            $value = trim($value);
            return function_exists('mb_strtolower') ? mb_strtolower($value, 'UTF-8') : strtolower($value);
        };
        if ($normalizeName($canonicalName) !== $normalizeName($requestedName)) {
            $reason = 'NO ADMIN ADDED/EXIST: request identity does not match';
            $employeeId = '';
            $canonicalName = '';
        } elseif ($existingRequest['status'] === 'approved') {
            $stmt = $pdo->prepare('SELECT name, fingerprint_status, fingerprint_employee_id FROM admins WHERE fingerprint_employee_id=?');
            $stmt->execute([$employeeId]);
            $admin = $stmt->fetch();
            $accepted = $admin && $admin['fingerprint_status'] === 'pending'
                && $admin['fingerprint_employee_id'] === $employeeId
                && $normalizeName((string) $admin['name']) === $normalizeName($canonicalName);
            $reason = $accepted ? 'Admin verified; fingerprint enrollment authorized'
                : 'NO ADMIN ADDED/EXIST: admin enrollment authorization is no longer valid';
        } else {
            $reason = (string) ($existingRequest['reason'] ?? 'Admin fingerprint enrollment request is no longer active');
            if ($existingRequest['status'] === 'completed') $reason = 'Admin fingerprint is already enrolled';
            $employeeId = '';
        }
    } else {
        $pdo->beginTransaction();
        try {
            if ($requestedName === '' || strlen($requestedName) > 40) {
                $reason = 'NO ADMIN ADDED/EXIST: invalid admin name';
            } else {
                $stmt = $pdo->prepare('SELECT phone, name, fingerprint_status, fingerprint_employee_id FROM admins
                    WHERE LOWER(TRIM(name))=LOWER(TRIM(?)) LIMIT 2 FOR UPDATE');
                $stmt->execute([$requestedName]);
                $matchingAdmins = $stmt->fetchAll();
                $reconciliationPending = false;
                if (count($matchingAdmins) === 1 && !empty($matchingAdmins[0]['fingerprint_employee_id'])) {
                    $pendingCommand = $pdo->prepare("SELECT command_id FROM device_commands
                        WHERE device_id=? AND command_code='ADMIN_FP_RECONCILE' AND status='pending'
                          AND JSON_UNQUOTE(JSON_EXTRACT(payload, '$.employee_id'))=? LIMIT 1");
                    $pendingCommand->execute([$deviceId, $matchingAdmins[0]['fingerprint_employee_id']]);
                    $reconciliationPending = (bool) $pendingCommand->fetch();
                }
                $normalizeName = static function (string $value): string {
                    $value = trim($value);
                    return function_exists('mb_strtolower') ? mb_strtolower($value, 'UTF-8') : strtolower($value);
                };
                if (count($matchingAdmins) === 0) {
                    $reason = 'NO ADMIN ADDED/EXIST: name must match a dashboard admin';
                } elseif (count($matchingAdmins) > 1) {
                    $reason = 'NO ADMIN ADDED/EXIST: admin name is ambiguous; make dashboard names unique';
                } elseif ($reconciliationPending) {
                    $reason = 'Admin fingerprint reconciliation is in progress; retry enrollment after it completes';
                } elseif ($matchingAdmins[0]['fingerprint_status'] === 'enrolled') {
                    $reason = 'Admin fingerprint is already enrolled';
                } else {
                    $admin = $matchingAdmins[0];
                    $accepted = true;
                    $canonicalName = (string) $admin['name'];
                    $canonicalPhone = (string) $admin['phone'];
                    $employeeId = (string) ($admin['fingerprint_employee_id'] ?? '');
                    if ($employeeId === '') $employeeId = 'admin-fingerprint-' . bin2hex(random_bytes(8));
                    $reason = 'Admin verified; fingerprint enrollment authorized';
                    $stmt = $pdo->prepare('UPDATE admins SET fingerprint_status=?, fingerprint_employee_id=? WHERE phone=?');
                    $stmt->execute(['pending', $employeeId, $canonicalPhone]);
                    $stmt = $pdo->prepare('SELECT fingerprint_status, fingerprint_employee_id FROM admins WHERE phone=?');
                    $stmt->execute([$canonicalPhone]);
                    $updatedAdmin = $stmt->fetch();
                    if (!$updatedAdmin || $updatedAdmin['fingerprint_status'] !== 'pending'
                        || $updatedAdmin['fingerprint_employee_id'] !== $employeeId) {
                        throw new RuntimeException('Matched dashboard admin could not be marked pending for fingerprint enrollment');
                    }
                }
            }

            $stmt = $pdo->prepare('INSERT INTO admin_enrollment_requests
                (request_id,device_id,admin_phone,admin_name,command_raw,employee_id,status,reason,created_at,updated_at)
                VALUES (?,?,?,?,?,?,?,?,?,?)');
            $now = now_utc();
            $stmt->execute([
                $requestId,
                $deviceId,
                $accepted ? $canonicalPhone : $senderPhone,
                $canonicalName !== '' ? $canonicalName : $requestedName,
                (string) ($payload['command_raw'] ?? ''),
                $accepted ? $employeeId : null,
                $accepted ? 'approved' : 'rejected',
                $reason,
                $now,
                $now,
            ]);
            $pdo->commit();
        } catch (Throwable $e) {
            if ($pdo->inTransaction()) $pdo->rollBack();
            throw $e;
        }
    }

    $response = [
        'type' => 'ADMIN_ENROLLMENT_AUTH',
        'request_id' => $requestId,
        'accepted' => $accepted,
        'reason' => $reason,
        'employee_id' => $employeeId,
        'name' => $canonicalName,
        'role' => 'ADMIN',
    ];
    $topic = "{$prefix}/{$deviceId}/commands";
    $mqtt->publish($topic, json_encode($response, JSON_THROW_ON_ERROR), 1, false);
    $eventId = (string) ($payload['event_id'] ?? $requestId);
    $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
}

function complete_admin_fingerprint_enrollment(PDO $pdo, string $deviceId, array $payload): bool {
    $employeeId = trim((string) ($payload['employee_id'] ?? $payload['emp_id'] ?? ''));
    $name = trim((string) ($payload['name'] ?? ''));
    $slot = filter_var($payload['fingerprint_slot'] ?? null, FILTER_VALIDATE_INT);
    $slots = $payload['fingerprint_slots'] ?? [];
    if (!is_array($slots) || count($slots) !== 3 || $slot === false || $slot < 1 || $slot >= 128
        || $employeeId === '' || $name === '') {
        throw new RuntimeException('Admin enrollment payload is missing a valid employee ID, name, primary slot, or three fingerprint slots');
    }
    $slots = array_values(array_unique(array_map('intval', $slots)));
    if (count($slots) !== 3 || !in_array($slot, $slots, true)) {
        throw new RuntimeException('Admin enrollment payload contains duplicate slots or does not include the primary slot');
    }
    foreach ($slots as $fingerprintSlot) {
        if ($fingerprintSlot < 1 || $fingerprintSlot >= 128) {
            throw new RuntimeException('Admin enrollment payload contains an out-of-range fingerprint slot');
        }
    }

    $pdo->beginTransaction();
    try {
        $stmt = $pdo->prepare('SELECT phone, name, fingerprint_status, fingerprint_employee_id, fingerprint_slots FROM admins WHERE fingerprint_employee_id=? FOR UPDATE');
        $stmt->execute([$employeeId]);
        $admin = $stmt->fetch();
        if (!$admin || strcasecmp(trim((string) $admin['name']), $name) !== 0) {
            $pdo->rollBack();
            throw new RuntimeException('No dashboard admin matches the fingerprint enrollment employee ID and name');
        }
        $slots = array_values(array_unique(array_map('intval', $slots)));
        $expectedSlots = $slots;
        sort($expectedSlots);
        if ($admin['fingerprint_status'] === 'enrolled') {
            $existingSlots = json_decode((string) ($admin['fingerprint_slots'] ?? '[]'), true);
            $existingSlots = is_array($existingSlots) ? array_values(array_unique(array_map('intval', $existingSlots))) : [];
            sort($existingSlots);
            $pdo->rollBack();
            if ($existingSlots !== $expectedSlots) {
                throw new RuntimeException('Admin is already enrolled with a different set of fingerprint slots');
            }
            fingerprint_template_record_event($pdo, (string) ($payload['event_id'] ?? ''), $deviceId, 'admin_enrollment_success');
            return true;
        }
        if (!in_array($admin['fingerprint_status'], ['pending', 'failed'], true)) {
            $pdo->rollBack();
            throw new RuntimeException('Dashboard admin fingerprint status is not pending or failed');
        }

        $stmt = $pdo->prepare('UPDATE admins SET fingerprint_status=?, fingerprint_slots=?, fingerprint_enrolled_at=? WHERE phone=?');
        $stmt->execute(['enrolled', json_encode($slots, JSON_THROW_ON_ERROR), now_utc(), $admin['phone']]);
        $stmt = $pdo->prepare("UPDATE admin_enrollment_requests SET status='completed', updated_at=?
            WHERE device_id=? AND employee_id=? AND status IN ('approved','failed')");
        $stmt->execute([now_utc(), $deviceId, $employeeId]);
        $pdo->commit();
        fingerprint_template_record_event($pdo, (string) ($payload['event_id'] ?? ''), $deviceId, 'admin_enrollment_success');
        return true;
    } catch (Throwable $e) {
        if ($pdo->inTransaction()) $pdo->rollBack();
        throw $e;
    }
}

function mqtt_handle_event(PDO $pdo, MqttClient $mqtt, string $prefix, string $deviceId, array $payload): void {
    prune_expired_device_commands($pdo);
    $eventId = $payload['event_id'] ?? null;
    $eventType = $payload['event_type'] ?? null;
    if (!$eventId || !$eventType) {
        fwrite(STDERR, "[mqtt] Dropped malformed event (missing event_id/event_type) from {$deviceId}\n");
        return;
    }

    if ($eventType === 'admin_enrollment_request') {
        mqtt_handle_admin_enrollment_request($pdo, $mqtt, $prefix, $deviceId, $payload);
        return;
    }

    if ($eventType === 'fingerprint_template_backup') {
        $revision = fingerprint_template_store($pdo, (string) $eventId, $deviceId, $payload);
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", json_encode([
            'template_revision' => $revision,
        ], JSON_THROW_ON_ERROR), 1, false);
        return;
    }

    if ($eventType !== 'fingerprint_restore_request' && mqtt_event_exists($pdo, (string) $eventId)) {
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    if ($eventType === 'fingerprint_template_restore_result') {
        $slot = filter_var($payload['fingerprint_slot'] ?? null, FILTER_VALIDATE_INT);
        if ($slot === false || $slot < 1 || $slot >= 128) {
            throw new RuntimeException('Invalid fingerprint template restore result');
        }
        $success = !empty($payload['success']);
        $stmt = $pdo->prepare('UPDATE fingerprint_templates
            SET last_restored_at=?, restore_error=?
            WHERE device_id=? AND fingerprint_slot=? AND template_revision=?');
        $stmt->execute([
            $success ? now_utc() : null,
            $success ? null : substr((string) ($payload['reason'] ?? 'Restore failed'), 0, 255),
            $deviceId,
            $slot,
            (string) ($payload['template_revision'] ?? ''),
        ]);
        fingerprint_template_record_event($pdo, (string) $eventId, $deviceId, 'fingerprint_template_restore_result');
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    if ($eventType === 'fingerprint_restore_request') {
        $stmt = $pdo->prepare('SELECT ft.*, e.name AS current_employee_name,
            e.role AS current_employee_role, e.status AS current_employee_status,
            a.name AS current_admin_name
            FROM fingerprint_templates ft
            LEFT JOIN employees e ON e.id = ft.employee_id
            LEFT JOIN admins a ON a.fingerprint_employee_id = ft.employee_id AND a.fingerprint_status = \'enrolled\'
            WHERE ft.device_id = ? AND (e.id IS NOT NULL OR a.phone IS NOT NULL)
            ORDER BY ft.fingerprint_slot');
        $stmt->execute([$deviceId]);
        $topic = "{$prefix}/{$deviceId}/commands";
        $templateCount = 0;
        foreach ($stmt->fetchAll() as $row) {
            $template = fingerprint_template_decrypt($row);
            $name = (string) ($row['current_admin_name'] ?: $row['current_employee_name'] ?: $row['employee_name']);
            $role = $row['current_admin_name'] ? 'ADMIN' : ($row['current_employee_role'] ?: $row['employee_role']);
            $active = $row['current_admin_name'] !== null || $row['current_employee_status'] === 'active';
            $revision = fingerprint_template_revision(
                (string) $row['template_sha256'],
                (string) $row['employee_id'],
                $name,
                (string) $role,
                $active,
                (int) $row['template_format']
            );
            if (!hash_equals((string) $row['template_revision'], $revision)
                || $row['employee_name'] !== $name || $row['employee_role'] !== $role
                || (bool) $row['employee_active'] !== $active) {
                $pdo->prepare('UPDATE fingerprint_templates
                    SET employee_name=?, employee_role=?, employee_active=?, template_revision=?,
                        last_restored_at=NULL, restore_error=NULL, updated_at=?
                    WHERE device_id=? AND fingerprint_slot=?')->execute([
                    $name,
                    $role,
                    $active ? 1 : 0,
                    $revision,
                    now_utc(),
                    $deviceId,
                    (int) $row['fingerprint_slot'],
                ]);
            }
            $command = [
                'type' => 'RESTORE_TEMPLATE',
                'transfer_id' => (string) $eventId,
                'employee_id' => $row['employee_id'],
                'name' => $name,
                'role' => $role,
                'active' => $active,
                'fingerprint_slot' => (int) $row['fingerprint_slot'],
                'template_format' => (int) $row['template_format'],
                'template_sha256' => $row['template_sha256'],
                'template_revision' => $revision,
                'template_data' => base64_encode($template),
            ];
            $mqtt->publish($topic, json_encode($command, JSON_THROW_ON_ERROR), 1, false);
            $templateCount++;
        }
        $mqtt->publish($topic, json_encode([
            'type' => 'RESTORE_COMPLETE',
            'transfer_id' => (string) $eventId,
            'template_count' => $templateCount,
        ], JSON_THROW_ON_ERROR), 1, false);
        fingerprint_template_record_event($pdo, (string) $eventId, $deviceId, 'fingerprint_restore_request');
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    // Command acknowledgements are idempotent and never claim physical success
    // until the device reports the resulting lock state in a status message.
    $commandId = $payload['command_id'] ?? null;
    $eventStatus = null;
    if ($commandId && in_array($eventType, ['command_ack', 'command_applied', 'command_failed', 'command_rejected', 'command_timed_out'], true)) {
        $successValue = filter_var($payload['success'] ?? true, FILTER_VALIDATE_BOOLEAN);
        if ($eventType === 'command_rejected' || ($eventType === 'command_failed' && !$successValue)) {
            $eventStatus = 'rejected';
        } elseif ($eventType === 'command_timed_out') {
            $eventStatus = 'timed_out';
        } elseif ($eventType === 'command_failed' || $eventType === 'command_ack') {
            $eventStatus = $successValue ? 'confirmed' : 'failed';
        } else {
            $eventStatus = 'confirmed';
        }

        $stmt = $pdo->prepare("UPDATE device_commands SET status=?, acknowledged_at=?, failure_reason=?
          WHERE command_id=? AND device_id=? AND status='pending'");
        $stmt->execute([$eventStatus, now_utc(), $payload['reason'] ?? null, $commandId, $deviceId]);
        if ($eventStatus === 'confirmed') {
            $command = $pdo->prepare('SELECT command_code, payload, requested_by FROM device_commands WHERE command_id=? AND device_id=?');
            $command->execute([$commandId, $deviceId]);
            $commandRow = $command->fetch();
            if ($commandRow && $commandRow['command_code'] === 'DELETE_USER') {
                $deletePayload = json_decode($commandRow['payload'], true);
                if (!empty($deletePayload['employee_id'])) {
                    $pdo->prepare('DELETE FROM employees WHERE id=?')->execute([$deletePayload['employee_id']]);
                    $pdo->prepare('DELETE FROM fingerprint_templates WHERE device_id=? AND employee_id=?')
                        ->execute([$deviceId, $deletePayload['employee_id']]);
                }
            }
            if ($commandRow && $commandRow['command_code'] === 'DELETE_ADMIN_FINGERPRINT') {
                $deletePayload = json_decode($commandRow['payload'], true);
                $employeeId = (string) ($deletePayload['employee_id'] ?? '');
                if ($employeeId !== '') {
                    $pdo->beginTransaction();
                    try {
                        $pdo->prepare('DELETE FROM fingerprint_templates WHERE device_id=? AND employee_id=?')
                            ->execute([$deviceId, $employeeId]);
                        $pdo->prepare('DELETE FROM admins WHERE fingerprint_employee_id=?')
                            ->execute([$employeeId]);
                        $pdo->commit();
                    } catch (Throwable $e) {
                        if ($pdo->inTransaction()) $pdo->rollBack();
                        throw $e;
                    }
                    mqtt_publish_sms_policy($pdo, $mqtt, $prefix, $deviceId);
                }
            }
            if ($commandRow && $commandRow['command_code'] === 'DELETE_ADMIN_FINGERPRINT') {
                $deletePayload = json_decode($commandRow['payload'], true);
                $employeeId = trim((string) ($deletePayload['employee_id'] ?? ''));
                if ($employeeId !== '') {
                    $pdo->beginTransaction();
                    try {
                        $pdo->prepare('DELETE FROM fingerprint_templates WHERE device_id=? AND employee_id=?')
                            ->execute([$deviceId, $employeeId]);
                        $pdo->prepare('DELETE FROM admins WHERE fingerprint_employee_id=?')
                            ->execute([$employeeId]);
                        $pdo->commit();
                    } catch (Throwable $e) {
                        if ($pdo->inTransaction()) $pdo->rollBack();
                        throw $e;
                    }
                    mqtt_publish_sms_policy($pdo, $mqtt, $prefix, $deviceId);
                }
            }
            if ($commandRow && $commandRow['command_code'] === 'ADMIN_FP_RECONCILE') {
                $reconcilePayload = json_decode($commandRow['payload'], true);
                $employeeId = trim((string) ($reconcilePayload['employee_id'] ?? ''));
                if ($employeeId !== '') {
                    $pdo->beginTransaction();
                    try {
                        $reset = $pdo->prepare("UPDATE admins
                            SET fingerprint_status='not_enrolled', fingerprint_employee_id=NULL,
                                fingerprint_slots=NULL, fingerprint_enrolled_at=NULL
                            WHERE fingerprint_employee_id=? AND fingerprint_status='failed'");
                        $reset->execute([$employeeId]);
                        if ($reset->rowCount() !== 1) {
                            throw new RuntimeException('Failed admin enrollment changed before reconciliation completed');
                        }
                        $pdo->prepare('DELETE FROM fingerprint_templates WHERE device_id=? AND employee_id=?')
                            ->execute([$deviceId, $employeeId]);
                        $pdo->prepare("UPDATE admin_enrollment_requests
                            SET status='failed', reason='Fingerprint templates reconciled; retry by SMS', updated_at=?
                            WHERE device_id=? AND employee_id=? AND status IN ('approved','failed')")
                            ->execute([now_utc(), $deviceId, $employeeId]);
                        $pdo->commit();
                    } catch (Throwable $e) {
                        if ($pdo->inTransaction()) $pdo->rollBack();
                        $pdo->prepare("UPDATE device_commands SET status='failed', acknowledged_at=?,
                            failure_reason='Device cleanup succeeded but dashboard reconciliation failed'
                            WHERE command_id=? AND device_id=? AND status='confirmed'")
                            ->execute([now_utc(), $commandId, $deviceId]);
                        throw $e;
                    }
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
                    $pdo->prepare("UPDATE fingerprint_templates
                        SET employee_name=?, employee_role=?, employee_active=?, template_revision='',
                            last_restored_at=NULL, restore_error=NULL, updated_at=?
                        WHERE device_id=? AND employee_id=?")->execute([
                        $updatePayload['name'] ?? '',
                        $updatePayload['role'] ?? 'AUTHORIZED',
                        !empty($updatePayload['active']) ? 1 : 0,
                        now_utc(),
                        $deviceId,
                        $updatePayload['employee_id'],
                    ]);
                }
            }
        } else {
            $command = $pdo->prepare('SELECT command_code, payload, requested_by FROM device_commands WHERE command_id=? AND device_id=?');
            $command->execute([$commandId, $deviceId]);
            $commandRow = $command->fetch();
        }
        if ($commandRow && $commandRow['command_code'] === 'SET_MODE') {
            $commandPayload = json_decode($commandRow['payload'], true);
            $detail = $eventStatus === 'confirmed' ? 'Device acknowledged mode command' : 'Device rejected mode command';
            if (!empty($payload['reason'])) {
                $detail .= ': ' . $payload['reason'];
            }
            if ($eventStatus === 'confirmed' && is_array($commandPayload) && ($commandPayload['mode'] ?? null) === 'GUEST') {
                $schedule = $commandPayload['schedule'] ?? null;
                if (is_array($schedule) && isset($schedule[0]['start'], $schedule[0]['end'])) {
                    $detail = 'Guest access scheduled: ' . $schedule[0]['start'] . ' to ' . $schedule[0]['end'];
                } elseif (is_numeric($commandPayload['minutes'] ?? null)) {
                    $detail = 'Guest access timed: ' . $commandPayload['minutes'] . ' minutes';
                }
            }
            $log = $pdo->prepare(
                "INSERT IGNORE INTO access_log (event_id, event_type, mode, detail, device_id, synced_at, source, actor_type, actor_id)
                 VALUES (?, 'dashboard_command', ?, ?, ?, ?, 'dashboard', 'admin', ?)"
            );
            $log->execute([
                $eventId,
                is_array($commandPayload) ? ($commandPayload['mode'] ?? null) : null,
                $detail,
                $deviceId,
                now_utc(),
                $commandRow['requested_by'] ?? null,
            ]);
        }
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    if (in_array($eventType, ['enrollment_success', 'fingerprint_enrolled'], true)) {
        $employeeId = $payload['employee_id'] ?? $payload['emp_id'] ?? null;
        $isAdminEnrollment = ($payload['role'] ?? '') === 'ADMIN';
        $completed = $employeeId && ($isAdminEnrollment
            ? complete_admin_fingerprint_enrollment($pdo, $deviceId, $payload)
            : complete_enrollment($pdo, (string) $employeeId, $payload));
        if (!$completed) {
            throw new RuntimeException('Enrollment event was invalid or could not be committed');
        }
        $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    if ($eventType === 'enrollment_failed') {
        $employeeId = $payload['employee_id'] ?? $payload['emp_id'] ?? null;
        if ($employeeId) {
            fail_enrollment($pdo, $employeeId);
            $pdo->prepare('DELETE FROM fingerprint_templates WHERE device_id=? AND employee_id=?')
                ->execute([$deviceId, $employeeId]);
            if (($payload['role'] ?? '') === 'ADMIN' && !empty($payload['phone'])) {
                $pdo->prepare("UPDATE admins SET fingerprint_status='failed' WHERE fingerprint_employee_id=? AND fingerprint_status='pending'")
                    ->execute([$employeeId]);
                $pdo->prepare("UPDATE admin_enrollment_requests SET status='failed', reason=?, updated_at=? WHERE device_id=? AND employee_id=? AND status='approved'")
                    ->execute([$payload['detail'] ?? 'Fingerprint enrollment failed', now_utc(), $deviceId, $employeeId]);
            }
        }
            $mqtt->publish("{$prefix}/{$deviceId}/ack/{$eventId}", '', 1);
        return;
    }

    if ($eventType === 'sms_command') {
        mqtt_handle_sms_command_event($pdo, $deviceId, $payload);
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

$pdo = null;
$clientId = env('MQTT_CLIENT_ID', 'door-lock-backend');
$reconnectDelay = max(1, (int) env('MQTT_RECONNECT_DELAY', 5));
$currentReconnectDelay = $reconnectDelay;
$mqttReconnectAttempt = 0;
$lastStatusLogAt = 0;

worker_log('info', 'worker_started', ['device_id' => $deviceId]);

while (true) {
    refresh_db_if_needed($pdo);
    $mqtt = new MqttClient($host, $port, $clientId);

    try {
        $mqttReconnectAttempt++;
        worker_log('info', 'mqtt_connecting', [
            'attempt' => $mqttReconnectAttempt,
            'retry_in_seconds' => $currentReconnectDelay,
            'tls' => $useTls,
        ]);
        $mqtt->connect($settings, true);
        worker_log('info', 'mqtt_connected', ['device_id' => $deviceId]);
        $mqttReconnectAttempt = 0;
        $currentReconnectDelay = $reconnectDelay;

        $mqtt->subscribe("{$prefix}/{$deviceId}/status", function (string $topic, string $message, bool $retained = false) use (&$pdo, $deviceId, &$lastStatusLogAt) {
            $payload = json_decode($message, true);
            if (!is_array($payload)) {
                worker_log('warning', 'invalid_status_payload', ['topic' => $topic]);
                return;
            }
            if (!refresh_db_if_needed($pdo)) {
                return;
            }
            try {
                mqtt_upsert_status($pdo, $deviceId, $payload, $retained);
                if ($retained || time() - $lastStatusLogAt >= 60) {
                    worker_log('info', 'device_status_stored', [
                        'device_id' => $deviceId,
                        'retained' => $retained,
                        'lock_state' => $payload['lock_state'] ?? 'UNKNOWN',
                        'reported_connectivity' => $payload['connectivity'] ?? 'unknown',
                        'queue_depth' => $payload['queue_depth'] ?? null,
                    ]);
                    $lastStatusLogAt = time();
                }
            } catch (\Throwable $e) {
                reset_db_connection();
                $pdo = null;
                worker_log('error', 'status_store_failed', ['device_id' => $deviceId, 'error' => $e->getMessage()]);
            }
        }, 1);

        $mqtt->subscribe("{$prefix}/{$deviceId}/events", function (string $topic, string $message) use (&$pdo, $mqtt, $prefix, $deviceId) {
            $payload = json_decode($message, true);
            if (!is_array($payload)) {
                worker_log('warning', 'invalid_event_payload', ['topic' => $topic]);
                return;
            }
            if (!refresh_db_if_needed($pdo)) {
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
                    worker_log('info', 'device_event_processed', [
                        'device_id' => $deviceId,
                        'event_type' => $evt['event_type'] ?? 'unknown',
                        'event_id' => $evt['event_id'] ?? null,
                        'command_id' => $evt['command_id'] ?? null,
                    ]);
                } catch (\Throwable $e) {
                    reset_db_connection();
                    $pdo = null;
                    $failureContext = [
                        'device_id' => $deviceId,
                        'event_type' => $evt['event_type'] ?? 'unknown',
                        'event_id' => $evt['event_id'] ?? null,
                        'exception' => get_class($e),
                        'error' => $e->getMessage(),
                    ];
                    if (in_array($evt['event_type'] ?? '', ['enrollment_success', 'fingerprint_enrolled', 'enrollment_failed'], true)) {
                        $slots = $evt['fingerprint_slots'] ?? null;
                        $failureContext['enrollment'] = [
                            'role' => $evt['role'] ?? null,
                            'has_employee_id' => !empty($evt['employee_id'] ?? $evt['emp_id'] ?? null),
                            'has_name' => !empty($evt['name']),
                            'has_phone' => !empty($evt['phone']),
                            'primary_slot' => $evt['fingerprint_slot'] ?? null,
                            'slot_count' => is_array($slots) ? count($slots) : null,
                        ];
                    }
                    worker_log('error', 'device_event_processing_failed', $failureContext);
                }
            }
        }, 1);

        $mqtt->registerLoopEventHandler(function (float $elapsedTime) use (&$pdo, $deviceId) {
            if (refresh_db_if_needed($pdo) && $pdo instanceof PDO) {
                worker_log_device_connectivity($pdo, $deviceId);
            }
        });

        $mqtt->loop(true);
        $mqtt->disconnect();
        worker_log('warning', 'mqtt_disconnected', ['retry_in_seconds' => $currentReconnectDelay]);
    } catch (\Throwable $e) {
        worker_log('error', 'mqtt_connection_error', [
            'error' => $e->getMessage(),
            'retry_in_seconds' => $currentReconnectDelay,
        ]);
        if ($mqtt->isConnected()) {
            try {
                $mqtt->disconnect();
            } catch (\Throwable $disconnectError) {
                worker_log('warning', 'mqtt_disconnect_cleanup_failed', ['error' => $disconnectError->getMessage()]);
            }
        }
    }

    sleep($currentReconnectDelay);
    $currentReconnectDelay = min($currentReconnectDelay * 2, 60);
}
