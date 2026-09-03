<?php
// api/employees.php
//
// Backs the Allow List. A person is inserted into employees only after the
// device reports that fingerprint enrollment succeeded.

require_once __DIR__ . '/../lib/enrollment.php';
require_once __DIR__ . '/../lib/mqtt.php';

function employees_list(): void {
    $pdo = get_db();
    ensure_enrollment_table($pdo);
    $employees = $pdo->query('SELECT id, name, role, status, created_at FROM employees ORDER BY name')->fetchAll();
    $pending = $pdo->query(
        "SELECT enrollment_id, employee_id AS id, name, role, 'unenrolled' AS status, status AS enrollment_status, created_at
         FROM employee_enrollments WHERE status IN ('pending', 'failed') ORDER BY name"
    )->fetchAll();
    json_response(array_merge($employees, $pending));
}

function employees_enroll(): void {
    $body = read_json_body();
    $name = trim((string) ($body['name'] ?? ''));
    $role = trim((string) ($body['role'] ?? '')) ?: null;
    if ($name === '') {
        json_response(['error' => 'name is required'], 400);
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

    mqtt_publish_command($deviceId, [
        'type' => 'REGISTER',
        'employee_id' => $enrollment['employee_id'],
        'emp_id' => $enrollment['employee_id'],
        'name' => $enrollment['name'],
    ]);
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
    $stmt = $pdo->prepare('SELECT * FROM employees WHERE id = ?');
    $stmt->execute([$id]);
    $existing = $stmt->fetch();
    if (!$existing) {
        json_response(['error' => 'Employee not found'], 404);
    }

    $body = read_json_body();
    $name = array_key_exists('name', $body) && $body['name'] !== null ? $body['name'] : $existing['name'];
    $role = array_key_exists('role', $body) && $body['role'] !== null ? $body['role'] : $existing['role'];
    $status = array_key_exists('status', $body) && $body['status'] !== null ? $body['status'] : $existing['status'];

    if (!in_array($status, ['active', 'inactive'], true)) {
        json_response(['error' => 'status must be "active" or "inactive"'], 400);
    }

    if (empty($existing['fingerprint_slot'])) {
        json_response(['error' => 'User has no synchronized fingerprint slot'], 409);
    }
    $fingerprintSlots = json_decode($existing['fingerprint_slots'] ?? '[]', true);
    if (!is_array($fingerprintSlots) || count($fingerprintSlots) === 0) {
        $fingerprintSlots = [(int)$existing['fingerprint_slot']];
    }
    $commandId = bin2hex(random_bytes(16));
    $deviceId = single_device_id($pdo);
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
        $pdo->prepare("UPDATE device_commands SET status='failed', failure_reason=? WHERE command_id=?")
            ->execute(['Device is offline or MQTT publish failed', $commandId]);
        json_response(['error' => 'Device is offline; update remains unapplied'], 503);
    }

    json_response(['command_id' => $commandId, 'status' => 'pending']);
}

function employees_delete(string $id, array $authAdmin): void {
    $pdo = get_db();
    $stmt = $pdo->prepare('SELECT id, fingerprint_slot, fingerprint_slots FROM employees WHERE id = ?');
    $stmt->execute([$id]);
    $employee = $stmt->fetch();
    if (!$employee) {
        json_response(['error' => 'Employee not found'], 404);
    }
    if (!$employee['fingerprint_slot']) {
        json_response(['error' => 'User has no synchronized fingerprint slot'], 409);
    }
    $fingerprintSlots = json_decode($employee['fingerprint_slots'] ?? '[]', true);
    if (!is_array($fingerprintSlots) || count($fingerprintSlots) === 0) {
        $fingerprintSlots = [(int)$employee['fingerprint_slot']];
    }
    $commandId = bin2hex(random_bytes(16));
    $payload = [
        'type' => 'DELETE_USER',
        'command_id' => $commandId,
        'employee_id' => $id,
        'fingerprint_slot' => (int)$employee['fingerprint_slot'],
        'fingerprint_slots' => array_values(array_map('intval', $fingerprintSlots)),
    ];
    $stmt = $pdo->prepare('INSERT INTO device_commands
        (command_id,device_id,command_code,payload,requested_by,requested_at)
        VALUES (?,?,?,?,?,?)');
    $deviceId = single_device_id($pdo);
    $stmt->execute([$commandId, $deviceId, 'DELETE_USER', json_encode($payload), $authAdmin['username'] ?? null, now_utc()]);
    if (!mqtt_publish_command($deviceId, $payload)) {
        $pdo->prepare("UPDATE device_commands SET status='failed', failure_reason=? WHERE command_id=?")
            ->execute(['Device is offline or MQTT publish failed', $commandId]);
        json_response(['error' => 'Device is offline; deletion remains unsent'], 503);
    }
    $pdo->prepare("UPDATE employees SET status='inactive' WHERE id=?")->execute([$id]);
    json_response(['command_id' => $commandId, 'status' => 'pending'], 202);
}
