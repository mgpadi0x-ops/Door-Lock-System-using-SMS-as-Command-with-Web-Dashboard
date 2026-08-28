<?php
// api/commands.php
//
// Backs the "mode/schedule configuration" dashboard page — ported from
// routes/commands.js. Dashboard-authenticated counterpart to the SMS MODE
// command; same effect on the device, different channel/credential (JWT +
// MFA session instead of the SMS PIN).
//
// GUEST mode default, as decided: the door stays unlocked for the entire
// window rather than relocking after one entry. Pass
// "relockAfterFirstEntry": true for single-use behavior — the device
// firmware just needs to honor that flag when present.

const DEVICE_VALID_MODES = ['NORMAL', 'LOCKDOWN', 'GUEST', 'MAINTENANCE'];

function devices_set_mode(string $deviceId, array $authAdmin): void {
    require_once __DIR__ . '/../lib/mqtt.php';

    $pdo = get_db();
    if (single_device_id($pdo) !== $deviceId) {
        json_response(['error' => 'Device not found'], 404);
    }

    $body = read_json_body();
    $mode = $body['mode'] ?? null;
    $minutes = $body['minutes'] ?? null;
    $relockAfterFirstEntry = $body['relockAfterFirstEntry'] ?? false;

    if (!in_array($mode, DEVICE_VALID_MODES, true)) {
        json_response(['error' => 'mode must be one of: ' . implode(', ', DEVICE_VALID_MODES)], 400);
    }

    $guestUntil = null;
    if ($mode === 'GUEST') {
        $windowMinutes = is_numeric($minutes) ? (float) $minutes : 0;
        if ($windowMinutes <= 0) {
            json_response(['error' => 'minutes is required and must be > 0 when mode is GUEST'], 400);
        }
        $guestUntil = gmdate('Y-m-d\TH:i:s\Z', time() + (int) round($windowMinutes * 60));
    }

    $command = [
        'type' => 'MODE',
        'mode' => $mode,
        'issued_by' => $authAdmin['username'],
    ];
    if ($mode === 'GUEST') {
        $command['minutes'] = (float) $minutes;
        $command['relockAfterFirstEntry'] = (bool) $relockAfterFirstEntry;
    }

    mqtt_publish_command($deviceId, $command);

    $detail = null;
    if ($mode === 'GUEST') {
        $relockText = $relockAfterFirstEntry ? 'true' : 'false';
        $detail = "Guest window: {$minutes} min, relockAfterFirstEntry={$relockText}";
    }
    $now = now_utc();
    $stmt = $pdo->prepare(
        "INSERT INTO access_log (event_type, admin_phone, mode, detail, device_id, device_timestamp, synced_at)
         VALUES ('dashboard_command', ?, ?, ?, ?, ?, ?)"
    );
    $stmt->execute([$authAdmin['phone'], $mode, $detail, $deviceId, $now, $now]);

    json_response(['message' => 'Command pending device confirmation', 'mode' => $mode, 'guest_until' => $guestUntil], 202);
}
