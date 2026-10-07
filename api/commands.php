<?php
// api/commands.php
//
// Backs the "mode/schedule configuration" dashboard page — ported from
// routes/commands.js. Dashboard-authenticated counterpart to the SMS MODE
// command; same effect on the device, different channel/credential (JWT +
// MFA session instead of the SMS PIN).
//
// Dashboard commands are recorded in device_commands first and enter the
// access log only after the device confirms the requested mode.

const DEVICE_VALID_MODES = ['LOCK', 'UNLOCK', 'ADMIN', 'AUTHORIZED', 'GUEST'];
const DEVICE_COMMAND_TIMEOUT_SECONDS = 45;

function prune_expired_device_commands(PDO $pdo): void {
    $stmt = $pdo->prepare(
        "UPDATE device_commands
         SET status = 'timed_out',
             acknowledged_at = NOW(),
             failure_reason = 'Device timed out waiting for confirmation'
         WHERE status = 'pending'
           AND TIMESTAMPDIFF(SECOND, requested_at, NOW()) > :timeout"
    );
    $stmt->execute([':timeout' => DEVICE_COMMAND_TIMEOUT_SECONDS]);
}

function devices_set_mode(string $deviceId, array $authAdmin): void {
    require_once __DIR__ . '/../lib/mqtt.php';

    $pdo = get_db();
    prune_expired_device_commands($pdo);
    if (single_device_id($pdo) !== $deviceId) {
        json_response(['error' => 'Device not found'], 404);
    }

    $body = read_json_body();
    $mode = $body['mode'] ?? null;
    $minutes = $body['minutes'] ?? null;
    $schedule = $body['schedule'] ?? null;

    if (!in_array($mode, DEVICE_VALID_MODES, true)) {
        json_response(['error' => 'mode must be one of: ' . implode(', ', DEVICE_VALID_MODES)], 400);
    }

    $guestUntil = null;
    if ($mode === 'GUEST') {
        $hasDuration = is_numeric($minutes) && is_finite((float) $minutes)
            && (float) $minutes > 0 && (float) $minutes <= 525600;
        $hasSchedule = is_array($schedule) && count($schedule) === 1;
        if ($minutes !== null && $minutes !== '' && !$hasDuration) {
            json_response(['error' => 'minutes must be greater than zero and no more than one year'], 400);
        }
        if (!$hasDuration && !$hasSchedule) {
            json_response(['error' => 'GUEST requires a duration of at most one year or exactly one schedule window'], 400);
        }
        if ($hasDuration && $schedule !== null) {
            json_response(['error' => 'Choose either a guest duration or one schedule window, not both'], 400);
        }
        if ($schedule !== null && (!$hasSchedule || count($schedule) !== 1)) {
            json_response(['error' => 'schedule must contain exactly one window'], 400);
        }
        if (is_array($schedule)) {
            $now = time();
            foreach ($schedule as $window) {
                $startValue = is_array($window) ? ($window['start'] ?? null) : null;
                $endValue = is_array($window) ? ($window['end'] ?? null) : null;
                $start = is_string($startValue) ? strtotime($startValue) : false;
                $end = is_string($endValue) ? strtotime($endValue) : false;
                if (!is_array($window) || empty($window['start']) || empty($window['end'])
                    || $start === false || $end === false || $start >= $end || $end <= $now) {
                    json_response(['error' => 'the guest window must have valid timestamps and end in the future'], 400);
                }
            }
        }
        if ($hasDuration) {
            $guestUntil = gmdate('Y-m-d\TH:i:s\Z', time() + (int) round((float) $minutes * 60));
        }
    }

    $deviceRow = $pdo->prepare('SELECT * FROM device_status WHERE device_id = ?');
    $deviceRow->execute([$deviceId]);
    $deviceStatus = device_with_computed_connectivity($deviceRow->fetch() ?: null);
    if (!$deviceStatus || ($deviceStatus['connectivity'] ?? 'offline') !== 'online') {
        prune_expired_device_commands($pdo);
        json_response(['error' => 'Device is offline or not responding'], 503);
    }

    $commandId = bin2hex(random_bytes(16));
    $command = [
        'type' => in_array($mode, ['LOCK', 'UNLOCK'], true) ? $mode : 'ACCESS_POLICY',
        'command_id' => $commandId,
        'mode' => $mode,
        'issued_by' => $authAdmin['username'],
    ];
    if ($mode === 'GUEST') {
        if ($hasDuration) {
            $command['minutes'] = (float) $minutes;
            $command['guest_until_epoch'] = time() + (int) round((float) $minutes * 60);
        }
        $command['schedule'] = $schedule;
        if ($hasSchedule) {
            $command['schedule_start_epoch'] = strtotime((string)$schedule[0]['start']);
            $command['schedule_end_epoch'] = strtotime((string)$schedule[0]['end']);
        }
    }
    if ($mode === 'AUTHORIZED') {
        $selected = is_array($body['allowed_slots'] ?? null) ? $body['allowed_slots'] : [];
        $command['allowed_slots'] = array_values(array_filter(array_map('intval', $selected), fn($slot) => $slot > 0 && $slot < 128));
    }

    $stmt = $pdo->prepare('INSERT INTO device_commands
        (command_id,device_id,command_code,payload,requested_by,requested_at)
        VALUES (?,?,?,?,?,?)');
    $stmt->execute([$commandId, $deviceId, 'SET_MODE', json_encode($command), $authAdmin['username'], now_utc()]);

    if (!mqtt_publish_command($deviceId, $command)) {
        $failed = $pdo->prepare("UPDATE device_commands SET status='failed', acknowledged_at=?, failure_reason='Command could not be published' WHERE command_id=? AND status='pending'");
        $failed->execute([now_utc(), $commandId]);
        json_response(['command_id' => $commandId, 'status' => 'failed', 'error' => 'Command could not be published'], 503);
    }

    json_response(['command_id' => $commandId, 'status' => 'pending', 'mode' => $mode, 'guest_until' => $guestUntil], 202);
}

function devices_command_status(string $deviceId, string $commandId): void {
    $pdo = get_db();
    $stmt = $pdo->prepare("SELECT command_id,status,JSON_UNQUOTE(JSON_EXTRACT(payload,'$.mode')) AS mode,
      requested_at,acknowledged_at,failure_reason
      FROM device_commands WHERE device_id=? AND command_id=?");
    $stmt->execute([$deviceId, $commandId]);
    $row = $stmt->fetch();
    if (!$row) json_response(['error' => 'Command not found'], 404);

    if (($row['status'] ?? '') === 'pending') {
        $ageSeconds = strtotime('now') - strtotime((string) $row['requested_at']);
        if ($ageSeconds > DEVICE_COMMAND_TIMEOUT_SECONDS) {
            $mark = $pdo->prepare("UPDATE device_commands
                SET status='timed_out', acknowledged_at=?, failure_reason='Device timed out waiting for confirmation'
                WHERE device_id=? AND command_id=? AND status='pending'");
            $mark->execute([now_utc(), $deviceId, $commandId]);
            $row['status'] = 'timed_out';
            $row['failure_reason'] = 'Device timed out waiting for confirmation';
        }
    }

    json_response($row);
}
