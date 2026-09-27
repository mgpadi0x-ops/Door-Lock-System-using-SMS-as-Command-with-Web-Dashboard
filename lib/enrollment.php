<?php
// Enrollment state shared by the dashboard API and MQTT listener.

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

function complete_enrollment(PDO $pdo, string $employeeId): void {
    ensure_enrollment_table($pdo);
    $stmt = $pdo->prepare('SELECT * FROM employee_enrollments WHERE employee_id = ? AND status = ?');
    $stmt->execute([$employeeId, 'pending']);
    $pending = $stmt->fetch();
    if (!$pending) {
        return;
    }

    $pdo->beginTransaction();
    try {
        if (($pending['role'] ?? '') === 'ADMIN') {
            $phone = trim((string) ($pending['phone'] ?? ''));
            if ($phone !== '') {
                $stmt = $pdo->prepare(
                    'INSERT INTO admins (phone, name, username, password_hash, added_by, added_at)
                     VALUES (?, ?, NULL, NULL, NULL, ?)
                     ON DUPLICATE KEY UPDATE name = VALUES(name), username = COALESCE(username, VALUES(username)), password_hash = COALESCE(password_hash, VALUES(password_hash)), added_by = COALESCE(added_by, VALUES(added_by)), added_at = VALUES(added_at)'
                );
                $stmt->execute([$phone, $pending['name'], now_utc()]);
            }
        } else {
            $stmt = $pdo->prepare('INSERT INTO employees (id, name, role, status, created_at) VALUES (?, ?, ?, ?, ?)
                ON DUPLICATE KEY UPDATE name = VALUES(name), role = VALUES(role), status = VALUES(status)');
            $stmt->execute([$pending['employee_id'], $pending['name'], $pending['role'], 'active', $pending['created_at']]);
        }

        $stmt = $pdo->prepare('UPDATE employee_enrollments SET status = ?, completed_at = ? WHERE enrollment_id = ?');
        $stmt->execute(['completed', now_utc(), $pending['enrollment_id']]);
        $pdo->commit();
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
