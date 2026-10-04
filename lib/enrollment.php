<?php
// Enrollment state shared by the dashboard API and MQTT listener.

function normalize_int_array($value): array {
    if (is_string($value) && $value !== '') {
        $decoded = json_decode($value, true);
        if (is_array($decoded)) {
            $value = $decoded;
        } else {
            $value = [];
        }
    }
    if (!is_array($value)) {
        $value = [];
    }
    $normalized = [];
    foreach ($value as $slot) {
        if (!is_int($slot) && !is_float($slot) && !is_numeric($slot)) {
            continue;
        }
        $slotValue = (int) $slot;
        if ($slotValue > 0 && $slotValue < 128 && !in_array($slotValue, $normalized, true)) {
            $normalized[] = $slotValue;
        }
    }
    return $normalized;
}

function ensure_enrollment_table(PDO $pdo): void {
    $pdo->exec(
        "CREATE TABLE IF NOT EXISTS employee_enrollments (
            enrollment_id VARCHAR(64) PRIMARY KEY,
            employee_id VARCHAR(64) NOT NULL UNIQUE,
            name VARCHAR(255) NOT NULL,
            phone VARCHAR(32) NULL,
            role VARCHAR(255) NULL,
            status ENUM('pending','completed','failed') NOT NULL DEFAULT 'pending',
            created_at DATETIME NOT NULL,
            completed_at DATETIME NULL
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4"
    );
}

function enrollment_create(PDO $pdo, string $name, ?string $role, ?string $phone = null): array {
    ensure_enrollment_table($pdo);
    $enrollmentId = bin2hex(random_bytes(16));
    $employeeId = 'employee-' . bin2hex(random_bytes(8));
    $stmt = $pdo->prepare(
        'INSERT INTO employee_enrollments (enrollment_id, employee_id, name, phone, role, status, created_at)
         VALUES (?, ?, ?, ?, ?, ?, ?)'
    );
    $stmt->execute([$enrollmentId, $employeeId, $name, $phone, $role, 'pending', now_utc()]);
    return [
        'enrollment_id' => $enrollmentId,
        'employee_id' => $employeeId,
        'name' => $name,
        'phone' => $phone,
        'role' => $role,
        'status' => 'pending',
    ];
}

function enrollment_status(PDO $pdo, string $enrollmentId): ?array {
    ensure_enrollment_table($pdo);
    $stmt = $pdo->prepare('SELECT enrollment_id, employee_id, name, phone, role, status, created_at, completed_at FROM employee_enrollments WHERE enrollment_id = ?');
    $stmt->execute([$enrollmentId]);
    return $stmt->fetch() ?: null;
}

function complete_enrollment(PDO $pdo, string $employeeId, array $result = []): bool {
    ensure_enrollment_table($pdo);
    $stmt = $pdo->prepare('SELECT * FROM employee_enrollments WHERE employee_id = ? AND status = ?');
    $stmt->execute([$employeeId, 'pending']);
    $pending = $stmt->fetch();
    $name = trim((string) ($pending['name'] ?? $result['name'] ?? ''));
    $role = (string) ($pending['role'] ?? $result['role'] ?? 'AUTHORIZED');
    $phone = $pending['phone'] ?? ($result['phone'] ?? null);
    if ($name === '' || strlen($name) > 40 || !in_array($role, ['ADMIN', 'AUTHORIZED'], true)) return false;

    $primarySlot = (int) ($result['fingerprint_slot'] ?? 0);
    $slots = normalize_int_array($result['fingerprint_slots'] ?? []);
    if (count($slots) > 3) return false;
    if ($slots === [] && $primarySlot > 0) $slots = [$primarySlot];
    foreach ($slots as $slot) {
        if ($slot < 1 || $slot >= 128) return false;
    }
    if ($primarySlot < 1 || $primarySlot >= 128 || !in_array($primarySlot, $slots, true)) return false;
    $slotsJson = json_encode($slots);
    $createdAt = $pending['created_at'] ?? now_utc();

    $pdo->beginTransaction();
    try {
        $stmt = $pdo->prepare('INSERT INTO employees (id, name, role, fingerprint_slot, fingerprint_slots, status, created_at)
            VALUES (?, ?, ?, ?, ?, ?, ?)
            ON DUPLICATE KEY UPDATE name = VALUES(name), role = VALUES(role), fingerprint_slot = VALUES(fingerprint_slot), fingerprint_slots = VALUES(fingerprint_slots), status = VALUES(status)');
        $stmt->execute([$employeeId, $name, $role, $primarySlot, $slotsJson, 'active', $createdAt]);

        if ($pending) {
            $stmt = $pdo->prepare('UPDATE employee_enrollments SET status = ?, completed_at = ? WHERE enrollment_id = ?');
            $stmt->execute(['completed', now_utc(), $pending['enrollment_id']]);
        } else {
            $stmt = $pdo->prepare('INSERT INTO employee_enrollments (enrollment_id, employee_id, name, phone, role, status, created_at, completed_at)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?) ON DUPLICATE KEY UPDATE name = VALUES(name), phone = VALUES(phone), role = VALUES(role), status = VALUES(status), completed_at = VALUES(completed_at)');
            $now = now_utc();
            $stmt->execute([bin2hex(random_bytes(16)), $employeeId, $name, $phone, $role, 'completed', $createdAt, $now]);
        }

        $pdo->commit();
        return true;
    } catch (Throwable $e) {
        $pdo->rollBack();
        throw $e;
    }
}

function fail_enrollment(PDO $pdo, string $employeeId): void {
    ensure_enrollment_table($pdo);
    $stmt = $pdo->prepare("UPDATE employee_enrollments SET status = 'failed' WHERE employee_id = ? AND status = 'pending'");
    $stmt->execute([$employeeId]);
}
