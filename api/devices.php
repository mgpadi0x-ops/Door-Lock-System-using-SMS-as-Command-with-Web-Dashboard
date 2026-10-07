<?php
// api/devices.php
//
// Backs the "lock status (locked/unlocked, mode, battery, connectivity)"
// dashboard page — ported from routes/devices.js. Status rows are written
// by mqtt_listener.php as devices check in; this file is read-only plus
// one action to request a fresh check-in on demand.

const DEVICE_STALE_AFTER_SECONDS = 180;
const VALID_DEVICE_COMMAND_STATUSES = ['pending', 'confirmed', 'rejected', 'failed', 'timed_out'];

function normalize_command_status(?string $status): ?string {
    if ($status === null || $status === '') {
        return null;
    }
    $status = strtolower(trim((string) $status));
    return in_array($status, VALID_DEVICE_COMMAND_STATUSES, true) ? $status : null;
}

function derive_command_status(?array $commandRow): ?string {
    if (!$commandRow) {
        return null;
    }
    return normalize_command_status($commandRow['status'] ?? null);
}

function derive_device_status_label(array $row, ?array $commandRow): string {
    $connectivity = strtolower((string) ($row['connectivity'] ?? 'unknown'));
    $lockState = strtoupper((string) ($row['lock_state'] ?? 'UNKNOWN'));
    $commandStatus = derive_command_status($commandRow);

    if ($connectivity === 'unknown') {
        return 'No fresh status yet';
    }
    if ($connectivity === 'offline') {
        return 'Last known state may be stale';
    }
    if (in_array($lockState, ['LOCK_REQUESTED', 'UNLOCK_REQUESTED'], true)) {
        return 'Movement in progress';
    }
    if ($commandStatus === 'pending') {
        return 'Awaiting device confirmation';
    }
    if ($commandStatus === 'confirmed') {
        return 'Command accepted by device';
    }
    if ($commandStatus === 'rejected') {
        return 'Command rejected by device';
    }
    if ($commandStatus === 'failed' || $commandStatus === 'timed_out') {
        return 'Command was not completed successfully';
    }
    if (in_array($lockState, ['LOCKED', 'UNLOCKED'], true)) {
        return 'Final reported physical state';
    }
    if ($connectivity === 'online') {
        return 'Online';
    }
    return 'Unknown';
}

// A device is considered offline if it hasn't checked in for a while,
// even if its last known row still says "online" — heartbeats stop the
// moment connectivity actually drops.
function device_with_computed_connectivity(?array $row, ?array $commandRow = null): ?array {
    if (!$row) {
        return $row;
    }
    if (!empty($row['last_seen'])) {
        $lastSeen = strtotime($row['last_seen'] . ' UTC');
        $secondsSinceSeen = time() - $lastSeen;
    } else {
        $secondsSinceSeen = PHP_INT_MAX;
    }

    if (empty($row['last_seen'])) {
        $row['connectivity'] = 'unknown';
    } else {
        $row['connectivity'] = ($secondsSinceSeen <= DEVICE_STALE_AFTER_SECONDS) ? 'online' : 'offline';
    }
    $row['command_status'] = derive_command_status($commandRow);
    $row['status_label'] = derive_device_status_label($row, $commandRow);
    $row['last_seen'] = $row['last_seen'] ?? null;
    return $row;
}

function devices_list(): void {
    $pdo = get_db();
    prune_expired_device_commands($pdo);
    $deviceId = single_device_id($pdo);
    if (!$deviceId) {
        json_response([]);
    }
    $stmt = $pdo->prepare('SELECT * FROM device_status WHERE device_id = ?');
    $stmt->execute([$deviceId]);
    $row = $stmt->fetch();
    $lastCommand = null;
    if ($row) {
        $cmd = $pdo->prepare('SELECT command_id,status,command_code,payload,requested_by,requested_at,failure_reason
          FROM device_commands WHERE device_id=? ORDER BY requested_at DESC LIMIT 1');
        $cmd->execute([$deviceId]);
        $lastCommand = $cmd->fetch() ?: null;
        $row['last_command'] = $lastCommand;
    }
    json_response($row ? [device_with_computed_connectivity($row, $lastCommand)] : []);
}

function devices_get(string $id): void {
    $pdo = get_db();
    prune_expired_device_commands($pdo);
    if (single_device_id($pdo) !== $id) {
        json_response(['error' => 'Device not found'], 404);
    }
    $stmt = $pdo->prepare('SELECT * FROM device_status WHERE device_id = ?');
    $stmt->execute([$id]);
    $row = $stmt->fetch();
    if (!$row) {
        json_response(['error' => 'Device not found'], 404);
    }
    $cmd = $pdo->prepare('SELECT command_id,status,command_code,payload,requested_by,requested_at,failure_reason
      FROM device_commands WHERE device_id=? ORDER BY requested_at DESC LIMIT 1');
    $cmd->execute([$id]);
    $lastCommand = $cmd->fetch() ?: null;
    $row['last_command'] = $lastCommand;
    json_response(device_with_computed_connectivity($row, $lastCommand));
}

// Mirrors the SMS "STATUS" command, but authenticated via dashboard login
// instead of the SMS PIN — useful for an on-demand refresh from the UI.
function devices_refresh(string $id, array $authAdmin): void {
    require_once __DIR__ . '/../lib/mqtt.php';

    $pdo = get_db();
    if (single_device_id($pdo) !== $id) {
        json_response(['error' => 'Device not found'], 404);
    }

    if (!mqtt_publish_command($id, ['type' => 'STATUS_REQUEST', 'requested_by' => $authAdmin['username']])) {
        json_response(['error' => 'Status request could not be published'], 503);
    }
    json_response(['message' => 'Status request sent'], 202);
}
