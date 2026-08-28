<?php
// api/access_log.php
//
// Backs the "access log / audit trail" dashboard page — ported from
// routes/accessLog.js. Read-only; rows only ever get written by the MQTT
// event handler (mqtt_listener.php) or the commands route.

function access_log_list(): void {
    $pdo = get_db();

    $deviceId = single_device_id($pdo);
    $eventType = $_GET['event_type'] ?? null;
    $limit = isset($_GET['limit']) ? (int) $_GET['limit'] : 100;
    if ($limit <= 0) {
        $limit = 100;
    }
    $limit = min($limit, 500); // cap to avoid accidentally dumping the whole table

    $sql = 'SELECT * FROM access_log WHERE 1=1';
    $params = [];

    if ($deviceId) {
        $sql .= ' AND device_id = ?';
        $params[] = $deviceId;
    }
    if ($eventType) {
        $sql .= ' AND event_type = ?';
        $params[] = $eventType;
    }

    // LIMIT is interpolated directly (not bound) since PDO's native
    // prepared statements for MySQL don't reliably accept a bound
    // parameter there — safe here because $limit was cast to int above.
    $sql .= ' ORDER BY synced_at DESC LIMIT ' . $limit;

    $stmt = $pdo->prepare($sql);
    $stmt->execute($params);
    json_response($stmt->fetchAll());
}
