<?php
// api/employees.php
//
// Backs the Allow List. A person is inserted into employees only after the
// device reports that fingerprint enrollment succeeded.

require_once __DIR__ . '/../lib/enrollment.php';
require_once __DIR__ . '/../lib/mqtt.php';

function employee_fingerprint_slots(array $employee): array {
    $primarySlot = (int) ($employee['fingerprint_slot'] ?? 0);
    $decoded = json_decode($employee['fingerprint_slots'] ?? '[]', true);
    $slots = is_array($decoded)
        ? array_values(array_unique(array_filter(array_map('intval', $decoded), fn($slot) => $slot > 0 && $slot < 128)))
        : [];
    if ($slots === [] && $primarySlot > 0 && $primarySlot < 128) $slots = [$primarySlot];
    if ($primarySlot > 0 && $primarySlot < 128 && !in_array($primarySlot, $slots, true)) {
        array_unshift($slots, $primarySlot);
    }
    return $slots;
}

function employees_list(): void {
    $pdo = get_db();
    ensure_enrollment_table($pdo);
    $deviceId = single_device_id($pdo);
    $stmt = $pdo->prepare('SELECT e.id, e.name, e.role, e.fingerprint_slot, e.fingerprint_slots, e.status, e.created_at,
        (SELECT COUNT(*) FROM fingerprint_templates ft WHERE ft.device_id = :backup_device AND ft.employee_id = e.id AND ft.template_revision <> \'\') AS template_backup_count,
        (SELECT GROUP_CONCAT(ft.fingerprint_slot ORDER BY ft.fingerprint_slot) FROM fingerprint_templates ft WHERE ft.device_id = :slots_device AND ft.employee_id = e.id AND ft.template_revision <> \'\') AS template_backup_slots,
        (SELECT COUNT(*) FROM fingerprint_templates ft WHERE ft.device_id = :restore_device AND ft.employee_id = e.id AND ft.last_restored_at IS NOT NULL) AS template_restored_count,
        (SELECT COUNT(*) FROM fingerprint_templates ft WHERE ft.device_id = :error_device AND ft.employee_id = e.id AND ft.restore_error IS NOT NULL) AS template_restore_error_count
        FROM employees e ORDER BY e.name');
    $stmt->execute([
        ':backup_device' => $deviceId,
        ':slots_device' => $deviceId,
        ':restore_device' => $deviceId,
        ':error_device' => $deviceId,
    ]);
    $employees = $stmt->fetchAll();
    json_response($employees);
}

function employees_enroll(): void {
    $body = read_json_body();
    $name = trim((string) ($body['name'] ?? ''));
    $role = trim((string) ($body['role'] ?? '')) ?: null;
    if ($name === '') {
        json_response(['error' => 'name is required'], 400);
    }
    if (strlen($name) > 40 || ($role !== null && !in_array($role, ['AUTHORIZED', 'ADMIN'], true))) {
        json_response(['error' => 'name must be at most 40 characters and role must be ADMIN or AUTHORIZED'], 400);
    }

    $pdo = get_db();
    $enrollment = enrollment_create($pdo, $name, $role);
    json_response($enrollment, 202);
}

function employees_start_enrollment(string $enrollmentId): void {
    $pdo = get_db();
    $enrollment = enrollment_status($pdo, $enrollmentId);
    if (!$enrollment) {
        json_response(['error' => 'Enrollment not found'], 404);
    }
    if ($enrollment['status'] !== 'pending') {
        json_response(['error' => 'This enrollment is no longer pending'], 409);
    }

    $deviceId = single_device_id($pdo);
    if (!$deviceId) {
        json_response(['error' => 'The door device is not available'], 503);
    }

    $stmt = $pdo->prepare('SELECT * FROM device_status WHERE device_id = ?');
    $stmt->execute([$deviceId]);
    $device = $stmt->fetch();
    $device = device_with_computed_connectivity($device ?: null);
    if (!$device || $device['connectivity'] !== 'online') {
        json_response(['error' => 'The door device is offline. Connect it before starting biometric scanning.'], 409);
    }

    $payload = [
        'type' => 'REGISTER',
        'employee_id' => $enrollment['employee_id'],
        'emp_id' => $enrollment['employee_id'],
        'name' => $enrollment['name'],
        'role' => $enrollment['role'] ?: 'AUTHORIZED',
    ];
    if (!mqtt_publish_command($deviceId, $payload)) {
        json_response(['error' => 'Device is offline or MQTT publish failed'], 503);
    }
    json_response(['status' => 'scanning', 'enrollment_id' => $enrollmentId], 202);
}

function employees_enrollment_status(string $enrollmentId): void {
    $status = enrollment_status(get_db(), $enrollmentId);
    if (!$status) {
        json_response(['error' => 'Enrollment not found'], 404);
    }
    json_response($status);
}

function employees_delete_enrollment(string $enrollmentId): void {
    $pdo = get_db();
    ensure_enrollment_table($pdo);
    $stmt = $pdo->prepare('DELETE FROM employee_enrollments WHERE enrollment_id = ? AND status <> ?');
    $stmt->execute([$enrollmentId, 'completed']);
    if ($stmt->rowCount() === 0) {
        json_response(['error' => 'Pending enrollment not found'], 404);
    }
    json_response(null, 204);
}

function employees_get(string $id): void {
    $pdo = get_db();
    $stmt = $pdo->prepare('SELECT * FROM employees WHERE id = ?');
    $stmt->execute([$id]);
    $row = $stmt->fetch();
    if (!$row) {
        json_response(['error' => 'Employee not found'], 404);
    }
    json_response($row);
}

function employees_create(): void {
    json_response(['error' => 'Users can only be enrolled locally by an authorized admin SMS'], 405);
}

function employees_update(string $id): void {
    $pdo = get_db();
    prune_expired_device_commands($pdo);
    $stmt = $pdo->prepare('SELECT * FROM employees WHERE id = ?');
    $stmt->execute([$id]);
    $existing = $stmt->fetch();
    if (!$existing) {
        json_response(['error' => 'Employee not found'], 404);
    }

    $body = read_json_body();
    $name = array_key_exists('name', $body) && $body['name'] !== null ? $body['name'] : $existing['name'];
    $role = array_key_exists('role', $body) && $body['role'] !== null ? $body['role'] : ($existing['role'] ?: 'AUTHORIZED');
    $status = array_key_exists('status', $body) && $body['status'] !== null ? $body['status'] : $existing['status'];
    if (!is_string($name) || !is_string($role)) {
        json_response(['error' => 'name and role must be strings'], 400);
    }
    $name = trim((string) $name);
    $role = trim((string) $role);

    if (!in_array($status, ['active', 'inactive'], true)) {
        json_response(['error' => 'status must be "active" or "inactive"'], 400);
    }
    if ($name === '' || strlen($name) > 40 || !in_array($role, ['ADMIN', 'AUTHORIZED'], true)) {
        json_response(['error' => 'name must be 1-40 characters and role must be ADMIN or AUTHORIZED'], 400);
    }

    if (empty($existing['fingerprint_slot'])) {
        json_response(['error' => 'User has no synchronized fingerprint slot'], 409);
    }
    $fingerprintSlots = employee_fingerprint_slots($existing);
    if (count($fingerprintSlots) > 3) {
        json_response(['error' => 'User has more fingerprint slots than the device supports'], 409);
    }
    $commandId = bin2hex(random_bytes(16));
    $deviceId = single_device_id($pdo);
    $deviceStatus = $pdo->prepare('SELECT * FROM device_status WHERE device_id = ?');
    $deviceStatus->execute([$deviceId]);
    $deviceRow = device_with_computed_connectivity($deviceStatus->fetch() ?: null);
    if (!$deviceRow || ($deviceRow['connectivity'] ?? 'offline') !== 'online') {
        json_response(['error' => 'Device is offline; update remains unapplied'], 503);
    }
    $payload = [
        'type' => 'UPDATE_USER',
        'command_id' => $commandId,
        'employee_id' => $id,
        'fingerprint_slot' => (int)$existing['fingerprint_slot'],
        'fingerprint_slots' => array_values(array_map('intval', $fingerprintSlots)),
        'name' => $name,
        'role' => $role ?: 'AUTHORIZED',
        'active' => $status === 'active',
    ];
    $stmt = $pdo->prepare('INSERT INTO device_commands
        (command_id,device_id,command_code,payload,requested_by,requested_at)
        VALUES (?,?,?,?,?,?)');
    $stmt->execute([$commandId, $deviceId, 'UPDATE_USER', json_encode($payload), null, now_utc()]);

    if (!mqtt_publish_command($deviceId, $payload)) {
        $failed = $pdo->prepare("UPDATE device_commands SET status='failed', acknowledged_at=?, failure_reason='Command could not be published' WHERE command_id=? AND status='pending'");
        $failed->execute([now_utc(), $commandId]);
        json_response(['error' => 'Device is offline or MQTT publish failed'], 503);
    }

    json_response(['command_id' => $commandId, 'status' => 'pending']);
}

function employees_delete(string $id, array $authAdmin): void {
    $pdo = get_db();
    prune_expired_device_commands($pdo);
    $stmt = $pdo->prepare('SELECT id, fingerprint_slot, fingerprint_slots FROM employees WHERE id = ?');
    $stmt->execute([$id]);
    $employee = $stmt->fetch();
    if (!$employee) {
        json_response(['error' => 'Employee not found'], 404);
    }
    if (!$employee['fingerprint_slot']) {
        json_response(['error' => 'User has no synchronized fingerprint slot'], 409);
    }
    $fingerprintSlots = employee_fingerprint_slots($employee);
    if (count($fingerprintSlots) === 0 || count($fingerprintSlots) > 3) {
        json_response(['error' => 'User fingerprint slots are invalid or unsupported'], 409);
    }
    $commandId = bin2hex(random_bytes(16));
    $payload = [
        'type' => 'DELETE_USER',
        'command_id' => $commandId,
        'employee_id' => $id,
        'fingerprint_slot' => (int)$employee['fingerprint_slot'],
        'fingerprint_slots' => array_values(array_map('intval', $fingerprintSlots)),
    ];
    $deviceId = single_device_id($pdo);
    $deviceStatus = $pdo->prepare('SELECT * FROM device_status WHERE device_id = ?');
    $deviceStatus->execute([$deviceId]);
    $deviceRow = device_with_computed_connectivity($deviceStatus->fetch() ?: null);
    if (!$deviceRow || ($deviceRow['connectivity'] ?? 'offline') !== 'online') {
        json_response(['error' => 'Device is offline; deletion remains unsent'], 503);
    }
    $stmt = $pdo->prepare('INSERT INTO device_commands
        (command_id,device_id,command_code,payload,requested_by,requested_at)
        VALUES (?,?,?,?,?,?)');
    $stmt->execute([$commandId, $deviceId, 'DELETE_USER', json_encode($payload), $authAdmin['username'] ?? null, now_utc()]);

    if (!mqtt_publish_command($deviceId, $payload)) {
        $failed = $pdo->prepare("UPDATE device_commands SET status='failed', acknowledged_at=?, failure_reason='Command could not be published' WHERE command_id=? AND status='pending'");
        $failed->execute([now_utc(), $commandId]);
        json_response(['error' => 'Device is offline or MQTT publish failed'], 503);
    }
    json_response(['command_id' => $commandId, 'status' => 'pending'], 202);
}
