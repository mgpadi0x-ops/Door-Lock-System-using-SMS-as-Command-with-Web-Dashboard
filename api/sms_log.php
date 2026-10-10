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
    $from = $_GET['from'] ?? '';
    $to = $_GET['to'] ?? '';
    $paged = ($_GET['paged'] ?? '') === '1';
    $limit = isset($_GET['limit']) ? (int) $_GET['limit'] : 100;
    if ($limit <= 0) {
        $limit = 100;
    }
    $limit = min($limit, 500);
    $offset = max(0, (int) ($_GET['offset'] ?? 0));
    foreach ([$from, $to] as $dateBound) {
        if ($dateBound !== '' && !preg_match('/^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}$/D', $dateBound)) {
            json_response(['error' => 'Invalid date filter'], 400);
            return;
        }
    }

    $sql = 'SELECT sms_log.*, sms_admin.name AS admin_name
        FROM sms_log
        LEFT JOIN admins AS sms_admin ON sms_admin.phone = sms_log.from_phone
        WHERE 1=1';
    $params = [];

    if ($deviceId) {
        $sql .= ' AND sms_log.device_id = ?';
        $params[] = $deviceId;
    }
    if ($accepted === 'true' || $accepted === 'false') {
        $sql .= ' AND sms_log.accepted = ?';
        $params[] = $accepted === 'true' ? 1 : 0;
    }
    if ($from !== '') {
        $sql .= ' AND sms_log.synced_at >= ?';
        $params[] = $from;
    }
    if ($to !== '') {
        $sql .= ' AND sms_log.synced_at <= ?';
        $params[] = $to;
    }

    if ($paged) {
        $countSql = 'SELECT COUNT(*) FROM sms_log WHERE 1=1';
        $countParams = [];
        if ($deviceId) {
            $countSql .= ' AND device_id = ?';
            $countParams[] = $deviceId;
        }
        if ($accepted === 'true' || $accepted === 'false') {
            $countSql .= ' AND accepted = ?';
            $countParams[] = $accepted === 'true' ? 1 : 0;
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

    $sql .= ' ORDER BY sms_log.synced_at DESC LIMIT ' . $limit;
    if ($paged) {
        $sql .= ' OFFSET ' . $offset;
    }

    $stmt = $pdo->prepare($sql);
    $stmt->execute($params);
    $rows = $stmt->fetchAll();
    json_response($paged ? ['rows' => $rows, 'total' => $total] : $rows);
}
