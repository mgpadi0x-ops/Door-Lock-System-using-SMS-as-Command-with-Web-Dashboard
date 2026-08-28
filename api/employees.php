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
    employees_enroll();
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

    $stmt = $pdo->prepare('UPDATE employees SET name = ?, role = ?, status = ? WHERE id = ?');
    $stmt->execute([$name, $role, $status, $id]);

    $stmt = $pdo->prepare('SELECT * FROM employees WHERE id = ?');
    $stmt->execute([$id]);
    json_response($stmt->fetch());
}

function employees_delete(string $id): void {
    $pdo = get_db();
    $stmt = $pdo->prepare('SELECT id FROM employees WHERE id = ?');
    $stmt->execute([$id]);
    if (!$stmt->fetch()) {
        json_response(['error' => 'Employee not found'], 404);
    }

    $stmt = $pdo->prepare('DELETE FROM employees WHERE id = ?');
    $stmt->execute([$id]);
    // Reminder: this only removes the dashboard record. Send a matching
    // DELETE <emp_id> SMS (or dashboard command) to also remove the
    // fingerprint from the sensor itself.
    json_response(null, 204);
}
