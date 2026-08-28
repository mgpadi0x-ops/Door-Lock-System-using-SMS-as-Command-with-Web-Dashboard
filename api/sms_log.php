<?php
// api/sms_log.php
//
// Backs the "SMS command history" dashboard page — ported from
// routes/smsLog.js. Every SMS the device received, accepted or rejected,
// once synced up from the device via mqtt_listener.php.

function sms_log_list(): void {
    $pdo = get_db();

    $deviceId = single_device_id($pdo);
    $accepted = $_GET['accepted'] ?? null;
    $limit = isset($_GET['limit']) ? (int) $_GET['limit'] : 100;
    if ($limit <= 0) {
        $limit = 100;
    }
    $limit = min($limit, 500);

    $sql = 'SELECT * FROM sms_log WHERE 1=1';
    $params = [];

    if ($deviceId) {
        $sql .= ' AND device_id = ?';
        $params[] = $deviceId;
    }
    if ($accepted === 'true' || $accepted === 'false') {
        $sql .= ' AND accepted = ?';
        $params[] = $accepted === 'true' ? 1 : 0;
    }

    $sql .= ' ORDER BY synced_at DESC LIMIT ' . $limit;

    $stmt = $pdo->prepare($sql);
    $stmt->execute($params);
    json_response($stmt->fetchAll());
}
