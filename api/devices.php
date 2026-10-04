<?php
// api/devices.php
//
// Backs the "lock status (locked/unlocked, mode, battery, connectivity)"
// dashboard page — ported from routes/devices.js. Status rows are written
// by mqtt_listener.php as devices check in; this file is read-only plus
// one action to request a fresh check-in on demand.

const DEVICE_STALE_AFTER_SECONDS = 180;

// A device is considered offline if it hasn't checked in for a while,
// even if its last known row still says "online" — heartbeats stop the
// moment connectivity actually drops.
function device_with_computed_connectivity(?array $row): ?array {
    if (!$row) {
        return $row;
    }
    if ($row['last_seen']) {
        $lastSeen = strtotime($row['last_seen'] . ' UTC');
        $secondsSinceSeen = time() - $lastSeen;
    } else {
        $secondsSinceSeen = PHP_INT_MAX;
    }
    if ($secondsSinceSeen > DEVICE_STALE_AFTER_SECONDS) {
        $row['connectivity'] = 'offline';
    }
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
    if ($row) {
        $cmd = $pdo->prepare('SELECT command_id,status,command_code,payload,requested_by,requested_at,failure_reason
          FROM device_commands WHERE device_id=? ORDER BY requested_at DESC LIMIT 1');
        $cmd->execute([$deviceId]);
        $row['last_command'] = $cmd->fetch() ?: null;
    }
    json_response($row ? [device_with_computed_connectivity($row)] : []);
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
    $row['last_command'] = $cmd->fetch() ?: null;
    json_response(device_with_computed_connectivity($row));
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
