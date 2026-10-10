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
    $from = $_GET['from'] ?? '';
    $to = $_GET['to'] ?? '';
    $paged = ($_GET['paged'] ?? '') === '1';
    $limit = isset($_GET['limit']) ? (int) $_GET['limit'] : 100;
    if ($limit <= 0) {
        $limit = 100;
    }
    $limit = min($limit, 500); // cap to avoid accidentally dumping the whole table
    $offset = max(0, (int) ($_GET['offset'] ?? 0));
    foreach ([$from, $to] as $dateBound) {
        if ($dateBound !== '' && !preg_match('/^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}$/D', $dateBound)) {
            json_response(['error' => 'Invalid date filter'], 400);
            return;
        }
    }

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
    if ($from !== '') {
        $sql .= ' AND access_log.synced_at >= ?';
        $params[] = $from;
    }
    if ($to !== '') {
        $sql .= ' AND access_log.synced_at <= ?';
        $params[] = $to;
    }

    if ($paged) {
        $countSql = 'SELECT COUNT(*) FROM access_log WHERE 1=1';
        $countParams = [];
        if ($deviceId) {
            $countSql .= ' AND device_id = ?';
            $countParams[] = $deviceId;
        }
        if ($eventType) {
            $countSql .= ' AND event_type = ?';
            $countParams[] = $eventType;
        }
        if ($from !== '') {
            $countSql .= ' AND synced_at >= ?';
            $countParams[] = $from;
        }
        if ($to !== '') {
            $countSql .= ' AND synced_at <= ?';
            $countParams[] = $to;
        }
        $countStmt = $pdo->prepare($countSql);
        $countStmt->execute($countParams);
        $total = (int) $countStmt->fetchColumn();
    }

    // LIMIT is interpolated directly (not bound) since PDO's native
    // prepared statements for MySQL don't reliably accept a bound
    // parameter there — safe here because $limit was cast to int above.
    $sql .= ' ORDER BY access_log.synced_at DESC LIMIT ' . $limit;
    if ($paged) {
        $sql .= ' OFFSET ' . $offset;
    }

    $stmt = $pdo->prepare($sql);
    $stmt->execute($params);
    $rows = $stmt->fetchAll();
    json_response($paged ? ['rows' => $rows, 'total' => $total] : $rows);
}
