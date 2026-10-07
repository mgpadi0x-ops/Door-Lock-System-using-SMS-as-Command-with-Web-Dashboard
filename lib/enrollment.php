<?php
// Enrollment state shared by the dashboard API and MQTT listener.

function ensure_enrollment_table(PDO $pdo): void {
    $pdo->exec(
        "CREATE TABLE IF NOT EXISTS employee_enrollments (
            enrollment_id VARCHAR(64) PRIMARY KEY,
            employee_id VARCHAR(64) NOT NULL UNIQUE,
            name VARCHAR(255) NOT NULL,
            role VARCHAR(255) NULL,
            status ENUM('pending','completed','failed') NOT NULL DEFAULT 'pending',
            created_at DATETIME NOT NULL,
            completed_at DATETIME NULL
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4"
    );
}

function enrollment_create(PDO $pdo, string $name, ?string $role): array {
    ensure_enrollment_table($pdo);
    $enrollmentId = bin2hex(random_bytes(16));
    $employeeId = 'employee-' . bin2hex(random_bytes(8));
    $stmt = $pdo->prepare(
        'INSERT INTO employee_enrollments (enrollment_id, employee_id, name, role, status, created_at)
         VALUES (?, ?, ?, ?, ?, ?)'
    );
        $stmt->execute([$enrollmentId, $employeeId, $name, $role, 'pending', now_utc()]);
    return [
        'enrollment_id' => $enrollmentId,
        'employee_id' => $employeeId,
        'name' => $name,
        'role' => $role,
        'status' => 'pending',
    ];
}

function enrollment_status(PDO $pdo, string $enrollmentId): ?array {
    ensure_enrollment_table($pdo);
    $stmt = $pdo->prepare('SELECT enrollment_id, employee_id, name, role, status, created_at, completed_at FROM employee_enrollments WHERE enrollment_id = ?');
    $stmt->execute([$enrollmentId]);
    return $stmt->fetch() ?: null;
}

function complete_enrollment(PDO $pdo, string $employeeId, array $result = []): bool {
    ensure_enrollment_table($pdo);
    $stmt = $pdo->prepare('SELECT * FROM employee_enrollments WHERE employee_id = ? AND status = ?');
    $stmt->execute([$employeeId, 'pending']);
    $pending = $stmt->fetch();
    $name = (string) ($pending['name'] ?? $result['name'] ?? '');
    $role = (string) ($pending['role'] ?? $result['role'] ?? 'AUTHORIZED');
    if ($name === '' || strlen($name) > 40 || !in_array($role, ['ADMIN', 'AUTHORIZED'], true)) return false;

    $slot = (int) ($result['fingerprint_slot'] ?? 0);
    $slots = $result['fingerprint_slots'] ?? [];
    if (!is_array($slots) || count($slots) > 3 || $slot < 1 || $slot >= 128) return false;
    $slots = array_values(array_unique(array_map('intval', $slots)));
    if ($slots === []) $slots = [$slot];
    foreach ($slots as $fingerprintSlot) {
        if ($fingerprintSlot < 1 || $fingerprintSlot >= 128) return false;
    }
    if (!in_array($slot, $slots, true)) return false;
    $slotsJson = json_encode($slots);

    $pdo->beginTransaction();
    try {
        $stmt = $pdo->prepare('INSERT INTO employees (id, name, role, fingerprint_slot, fingerprint_slots, status, created_at) VALUES (?, ?, ?, ?, ?, ?, ?)
                ON DUPLICATE KEY UPDATE name = VALUES(name), role = VALUES(role), fingerprint_slot = VALUES(fingerprint_slot), fingerprint_slots = VALUES(fingerprint_slots), status = VALUES(status)');
        $stmt->execute([
            $employeeId,
            $name,
            $role,
            $slots[0] ?? null,
            $slotsJson,
            'active',
            $pending['created_at'] ?? now_utc(),
        ]);

        if ($pending) {
            $stmt = $pdo->prepare('UPDATE employee_enrollments SET status = ?, completed_at = ? WHERE enrollment_id = ?');
            $stmt->execute(['completed', now_utc(), $pending['enrollment_id']]);
        } else {
            $stmt = $pdo->prepare('INSERT IGNORE INTO employee_enrollments (enrollment_id, employee_id, name, role, status, created_at, completed_at) VALUES (?, ?, ?, ?, ?, ?, ?)');
            $stmt->execute([
                bin2hex(random_bytes(16)),
                $employeeId,
                $name,
                $role,
                'completed',
                now_utc(),
                now_utc(),
            ]);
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

function prune_expired_admin_fingerprint_enrollments(PDO $pdo): void {
    $pdo->beginTransaction();
    try {
        $pdo->exec("UPDATE admin_enrollment_requests
            SET status='failed', reason='Admin fingerprint enrollment timed out; retry with ENROLL Name ADMIN', updated_at=UTC_TIMESTAMP()
            WHERE status='approved' AND updated_at < DATE_SUB(UTC_TIMESTAMP(), INTERVAL 15 MINUTE)");
                $pdo->exec("UPDATE admins
                        SET fingerprint_status='failed'
                        WHERE fingerprint_status='pending' AND fingerprint_employee_id IS NOT NULL
              AND NOT EXISTS (
                SELECT 1 FROM admin_enrollment_requests r
                                WHERE r.employee_id=admins.fingerprint_employee_id AND r.status='approved'
                  AND r.updated_at >= DATE_SUB(UTC_TIMESTAMP(), INTERVAL 15 MINUTE)
              )");
        $pdo->commit();
    } catch (Throwable $e) {
        if ($pdo->inTransaction()) $pdo->rollBack();
        throw $e;
    }
}
