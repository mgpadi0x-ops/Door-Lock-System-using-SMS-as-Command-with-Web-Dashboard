<?php
// api/admins.php
//
// Manages the admins table. The phone list is also the device SMS policy:
// an empty list means any SMS sender is accepted.

require_once __DIR__ . '/../lib/enrollment.php';

function admins_publish_sms_policy(PDO $pdo): void {
    require_once __DIR__ . '/../lib/mqtt.php';
    $phones = $pdo->query('SELECT phone FROM admins ORDER BY phone')->fetchAll(PDO::FETCH_COLUMN);
    mqtt_publish_command(single_device_id($pdo), ['type' => 'SMS_POLICY', 'phones' => $phones], true);
}

function admins_list(): void {
    $pdo = get_db();
    prune_expired_admin_fingerprint_enrollments($pdo);
    $deviceId = single_device_id($pdo);
    $stmt = $pdo->prepare(
        'SELECT a.phone, a.name, a.username, a.added_by,
            CASE
                WHEN a.added_by IS NULL OR a.added_by = \'\' OR a.added_by = \'seed\' THEN \'System\'
                ELSE COALESCE(creator.name, \'Unknown admin\')
            END AS added_by_name,
            a.added_at, a.fingerprint_status, a.fingerprint_slots,
            (SELECT COUNT(*) FROM fingerprint_templates ft WHERE ft.device_id = :backup_device AND ft.employee_id = a.fingerprint_employee_id AND ft.template_revision <> \'\') AS template_backup_count,
            (SELECT GROUP_CONCAT(ft.fingerprint_slot ORDER BY ft.fingerprint_slot) FROM fingerprint_templates ft WHERE ft.device_id = :slots_device AND ft.employee_id = a.fingerprint_employee_id AND ft.template_revision <> \'\') AS template_backup_slots,
            (SELECT COUNT(*) FROM fingerprint_templates ft WHERE ft.device_id = :error_device AND ft.employee_id = a.fingerprint_employee_id AND ft.restore_error IS NOT NULL) AS template_restore_error_count
         FROM admins a
         LEFT JOIN admins creator ON creator.phone = a.added_by
         ORDER BY a.added_at'
    );
    $stmt->execute([
        ':backup_device' => $deviceId,
        ':slots_device' => $deviceId,
        ':error_device' => $deviceId,
    ]);
    $admins = $stmt->fetchAll();
    admins_publish_sms_policy($pdo);
    json_response($admins);
}

function admins_create(array $authAdmin): void {
    $body = read_json_body();
    $phone = is_string($body['phone'] ?? null) ? trim($body['phone']) : '';
    $name = is_string($body['name'] ?? null) ? trim($body['name']) : '';
    $username = $body['username'] ?? null;
    $password = $body['password'] ?? null;

    if (!preg_match('/^\+[1-9][0-9]{7,14}$/D', $phone)) {
        json_response(['error' => 'phone must be an E.164 number, for example +639171234567'], 400);
    }
    if ($name === '' || strlen($name) > 40) {
        json_response(['error' => 'name is required and must be no more than 40 characters'], 400);
    }

    $pdo = get_db();
    $stmt = $pdo->prepare('SELECT phone FROM admins WHERE phone = ?');
    $stmt->execute([$phone]);
    if ($stmt->fetch()) {
        json_response(['error' => "An admin with phone \"{$phone}\" already exists"], 409);
    }

    // Dashboard login is optional — some admins may be SMS-only.
    $passwordHash = $password ? password_hash($password, PASSWORD_BCRYPT, ['cost' => 12]) : null;

    $stmt = $pdo->prepare(
        'INSERT INTO admins (phone, name, username, password_hash, added_by, added_at) VALUES (?, ?, ?, ?, ?, ?)'
    );
    $stmt->execute([$phone, $name, $username, $passwordHash, $authAdmin['phone'], now_utc()]);

    $stmt = $pdo->prepare('SELECT phone, name, username, added_by, added_at, fingerprint_status, fingerprint_slots FROM admins WHERE phone = ?');
    $stmt->execute([$phone]);
    admins_publish_sms_policy($pdo);
    json_response($stmt->fetch(), 201);
}

function admins_update(string $currentPhone, array $authAdmin): void {
    $body = read_json_body();
    $newPhone = trim((string) ($body['phone'] ?? ''));
    if (!preg_match('/^\+[1-9][0-9]{7,14}$/D', $newPhone)) {
        json_response(['error' => 'phone must be an E.164 number, for example +639171234567'], 400);
    }

    $pdo = get_db();
    $stmt = $pdo->prepare('SELECT phone, name, username FROM admins WHERE phone = ?');
    $stmt->execute([$currentPhone]);
    $currentAdmin = $stmt->fetch();
    if (!$currentAdmin) {
        json_response(['error' => 'Admin not found'], 404);
    }

    if (array_key_exists('name', $body) && !is_string($body['name'])) {
        json_response(['error' => 'name must be text'], 400);
    }
    if (array_key_exists('username', $body) && $body['username'] !== null && !is_string($body['username'])) {
        json_response(['error' => 'username must be text or null'], 400);
    }
    $newName = array_key_exists('name', $body) ? trim($body['name']) : $currentAdmin['name'];
    $newUsername = array_key_exists('username', $body)
        ? (is_string($body['username']) ? trim($body['username']) : null)
        : $currentAdmin['username'];
    $newUsername = $newUsername === '' ? null : $newUsername;
    if ($newName === '' || strlen($newName) > 40) {
        json_response(['error' => 'name is required and must be no more than 40 characters'], 400);
    }
    if ($newUsername !== null && strlen($newUsername) > 255) {
        json_response(['error' => 'username must be no more than 255 characters'], 400);
    }
    if ($newUsername !== null && $newUsername !== $currentAdmin['username']) {
        $stmt = $pdo->prepare('SELECT phone FROM admins WHERE username = ? AND phone <> ?');
        $stmt->execute([$newUsername, $currentPhone]);
        if ($stmt->fetch()) {
            json_response(['error' => 'An admin with that username already exists'], 409);
        }
    }

    if ($newPhone !== $currentPhone) {
        $stmt = $pdo->prepare('SELECT phone FROM admins WHERE phone = ?');
        $stmt->execute([$newPhone]);
        if ($stmt->fetch()) {
            json_response(['error' => 'An admin with that phone number already exists'], 409);
        }
    }

    $pdo->beginTransaction();
    try {
        $stmt = $pdo->prepare('UPDATE admins SET phone = ?, name = ?, username = ? WHERE phone = ?');
        $stmt->execute([$newPhone, $newName, $newUsername, $currentPhone]);
        if ($newPhone !== $currentPhone) {
            $stmt = $pdo->prepare('UPDATE admin_enrollment_requests SET admin_phone = ? WHERE admin_phone = ?');
            $stmt->execute([$newPhone, $currentPhone]);
        }
        $pdo->commit();
    } catch (Throwable $e) {
        if ($pdo->inTransaction()) $pdo->rollBack();
        throw $e;
    }

    $stmt = $pdo->prepare('SELECT phone, name, username, added_by, added_at, token_version, fingerprint_status, fingerprint_slots FROM admins WHERE phone = ?');
    $stmt->execute([$newPhone]);
    $updatedAdmin = $stmt->fetch();
    admins_publish_sms_policy($pdo);

    $response = [
        'phone' => $updatedAdmin['phone'],
        'name' => $updatedAdmin['name'],
        'username' => $updatedAdmin['username'],
        'added_by' => $updatedAdmin['added_by'],
        'added_at' => $updatedAdmin['added_at'],
        'fingerprint_status' => $updatedAdmin['fingerprint_status'],
        'fingerprint_slots' => $updatedAdmin['fingerprint_slots'],
    ];
    if (($authAdmin['phone'] ?? null) === $currentPhone) {
        $response['token'] = jwt_encode([
            'username' => $updatedAdmin['username'],
            'phone' => $updatedAdmin['phone'],
            'token_version' => (int) $updatedAdmin['token_version'],
            'stage' => 'authenticated',
        ], JWT_SECRET, jwt_expires_in_seconds());
    }
    json_response($response);
}

function admins_delete(string $phone, array $authAdmin): void {
    $pdo = get_db();
    $stmt = $pdo->prepare('SELECT phone, fingerprint_status, fingerprint_employee_id, fingerprint_slots FROM admins WHERE phone = ?');
    $stmt->execute([$phone]);
    $admin = $stmt->fetch();
    if (!$admin) {
        json_response(['error' => 'Admin not found'], 404);
    }

    if ($phone === $authAdmin['phone']) {
        json_response(['error' => "You can't remove your own admin account while logged in as it"], 400);
    }

    if ($admin['fingerprint_status'] === 'pending') {
        json_response(['error' => 'Admin fingerprint enrollment is pending; wait for it to finish before removal'], 409);
    }

    if ($admin['fingerprint_status'] === 'failed' && !empty($admin['fingerprint_employee_id'])) {
        json_response(['error' => 'Admin fingerprint enrollment failed or timed out; reconcile the device before removing this admin'], 409);
    }

    if ($admin['fingerprint_status'] === 'enrolled') {
        $slots = json_decode((string) ($admin['fingerprint_slots'] ?? '[]'), true);
        $slots = is_array($slots) ? array_values(array_unique(array_map('intval', $slots))) : [];
        $slots = array_values(array_filter($slots, fn($slot) => $slot > 0 && $slot < 128));
        if (empty($admin['fingerprint_employee_id']) || count($slots) !== 3) {
            json_response(['error' => 'Admin fingerprint slots are missing or invalid; reconcile the device before removing this admin'], 409);
        }

        require_once __DIR__ . '/../lib/mqtt.php';
        $deviceId = single_device_id($pdo);
        $deviceStatus = $pdo->prepare('SELECT * FROM device_status WHERE device_id = ?');
        $deviceStatus->execute([$deviceId]);
        $deviceRow = device_with_computed_connectivity($deviceStatus->fetch() ?: null);
        if (!$deviceRow || ($deviceRow['connectivity'] ?? 'offline') !== 'online') {
            json_response(['error' => 'Device is offline; admin removal is not complete until its fingerprints are deleted'], 503);
        }

        $commandId = bin2hex(random_bytes(16));
        $payload = [
            'type' => 'DELETE_USER',
            'command_id' => $commandId,
            'employee_id' => $admin['fingerprint_employee_id'],
            'fingerprint_slot' => $slots[0],
            'fingerprint_slots' => $slots,
        ];
        $stmt = $pdo->prepare('INSERT INTO device_commands
            (command_id,device_id,command_code,payload,requested_by,requested_at)
            VALUES (?,?,?,?,?,?)');
        $stmt->execute([$commandId, $deviceId, 'DELETE_ADMIN_FINGERPRINT', json_encode($payload), $authAdmin['username'] ?? null, now_utc()]);

        if (!mqtt_publish_command($deviceId, $payload)) {
            $failed = $pdo->prepare("UPDATE device_commands SET status='failed', acknowledged_at=?, failure_reason='Admin fingerprint deletion could not be published' WHERE command_id=? AND status='pending'");
            $failed->execute([now_utc(), $commandId]);
            json_response(['error' => 'Admin fingerprint deletion could not be sent to the device'], 503);
        }
        json_response(['command_id' => $commandId, 'device_id' => $deviceId, 'status' => 'pending'], 202);
    }

    $stmt = $pdo->prepare('DELETE FROM admins WHERE phone = ?');
    $stmt->execute([$phone]);
    admins_publish_sms_policy($pdo);
    json_response(null, 204);
}

function admins_reconcile_fingerprint(string $phone, array $authAdmin): void {
    $pdo = get_db();
    prune_expired_device_commands($pdo);
    $stmt = $pdo->prepare('SELECT phone, fingerprint_status, fingerprint_employee_id FROM admins WHERE phone=?');
    $stmt->execute([$phone]);
    $admin = $stmt->fetch();
    if (!$admin) {
        json_response(['error' => 'Admin not found'], 404);
    }
    if ($admin['fingerprint_status'] !== 'failed' || empty($admin['fingerprint_employee_id'])) {
        json_response(['error' => 'Only failed admin fingerprint enrollments with a saved employee ID can be reconciled'], 409);
    }

    $deviceId = single_device_id($pdo);
    $deviceStatus = $pdo->prepare('SELECT * FROM device_status WHERE device_id=?');
    $deviceStatus->execute([$deviceId]);
    $deviceRow = device_with_computed_connectivity($deviceStatus->fetch() ?: null);
    if (!$deviceRow || ($deviceRow['connectivity'] ?? 'offline') !== 'online') {
        json_response(['error' => 'Device is offline; connect it before reconciling fingerprints'], 503);
    }

    $stmt = $pdo->prepare("SELECT command_id FROM device_commands
        WHERE device_id=? AND command_code='ADMIN_FP_RECONCILE' AND status='pending'
          AND JSON_UNQUOTE(JSON_EXTRACT(payload, '$.employee_id'))=? LIMIT 1");
    $stmt->execute([$deviceId, $admin['fingerprint_employee_id']]);
    if ($stmt->fetch()) {
        json_response(['error' => 'Fingerprint reconciliation is already pending for this admin'], 409);
    }

    require_once __DIR__ . '/../lib/mqtt.php';
    $commandId = bin2hex(random_bytes(16));
    $payload = [
        'type' => 'ADMIN_FP_RECONCILE',
        'command_id' => $commandId,
        'employee_id' => $admin['fingerprint_employee_id'],
    ];
    $stmt = $pdo->prepare('INSERT INTO device_commands
        (command_id,device_id,command_code,payload,requested_by,requested_at)
        VALUES (?,?,?,?,?,?)');
    $stmt->execute([
        $commandId,
        $deviceId,
        'ADMIN_FP_RECONCILE',
        json_encode($payload, JSON_THROW_ON_ERROR),
        $authAdmin['username'] ?? null,
        now_utc(),
    ]);

    if (!mqtt_publish_command($deviceId, $payload)) {
        $failed = $pdo->prepare("UPDATE device_commands SET status='failed', acknowledged_at=?,
            failure_reason='Admin fingerprint reconciliation could not be published'
            WHERE command_id=? AND status='pending'");
        $failed->execute([now_utc(), $commandId]);
        json_response(['error' => 'Admin fingerprint reconciliation could not be sent to the device'], 503);
    }
    json_response(['command_id' => $commandId, 'device_id' => $deviceId, 'status' => 'pending'], 202);
}
