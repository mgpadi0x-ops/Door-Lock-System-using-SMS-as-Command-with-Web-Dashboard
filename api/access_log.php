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

        $sql = 'SELECT access_log.*,
            COALESCE(employee.name, fingerprint_admin.name, phone_admin.name, username_admin.name) AS actor_name
                FROM access_log
            LEFT JOIN employees AS employee ON employee.id = access_log.employee_id
            LEFT JOIN admins AS fingerprint_admin
                ON fingerprint_admin.fingerprint_employee_id = access_log.employee_id
                AND fingerprint_admin.fingerprint_status = \'enrolled\'
                LEFT JOIN admins AS phone_admin
                    ON phone_admin.phone = COALESCE(access_log.admin_phone, access_log.actor_phone)
                LEFT JOIN admins AS username_admin ON username_admin.username = access_log.actor_id
                WHERE 1=1';
    $params = [];

    if ($deviceId) {
        $sql .= ' AND access_log.device_id = ?';
        $params[] = $deviceId;
    }
    if ($eventType) {
        $sql .= ' AND access_log.event_type = ?';
        $params[] = $eventType;
    }

    // LIMIT is interpolated directly (not bound) since PDO's native
    // prepared statements for MySQL don't reliably accept a bound
    // parameter there — safe here because $limit was cast to int above.
    $sql .= ' ORDER BY access_log.synced_at DESC LIMIT ' . $limit;

    $stmt = $pdo->prepare($sql);
    $stmt->execute($params);
    json_response($stmt->fetchAll());
}
