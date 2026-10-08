<?php

function fingerprint_template_key(): string {
    $encoded = (string) env('FINGERPRINT_TEMPLATE_KEY', '');
    $key = base64_decode($encoded, true);
    if (!is_string($key) || strlen($key) !== 32) {
        throw new RuntimeException('FINGERPRINT_TEMPLATE_KEY must be a base64-encoded 32-byte key');
    }
    return $key;
}

function fingerprint_template_aad(string $deviceId, int $slot, string $employeeId, int $format): string {
    return implode('|', ['fingerprint-template', $deviceId, (string) $slot, $employeeId, (string) $format]);
}

function fingerprint_template_encrypt(string $template, string $deviceId, int $slot, string $employeeId, int $format): array {
    $nonce = random_bytes(12);
    $tag = '';
    $ciphertext = openssl_encrypt(
        $template,
        'aes-256-gcm',
        fingerprint_template_key(),
        OPENSSL_RAW_DATA,
        $nonce,
        $tag,
        fingerprint_template_aad($deviceId, $slot, $employeeId, $format),
        16
    );
    if (!is_string($ciphertext) || strlen($tag) !== 16) {
        throw new RuntimeException('Fingerprint template encryption failed');
    }
    return ['ciphertext' => $ciphertext, 'nonce' => $nonce, 'tag' => $tag];
}

function fingerprint_template_decrypt(array $row): string {
    $template = openssl_decrypt(
        (string) $row['template_ciphertext'],
        'aes-256-gcm',
        fingerprint_template_key(),
        OPENSSL_RAW_DATA,
        (string) $row['nonce'],
        (string) $row['auth_tag'],
        fingerprint_template_aad(
            (string) $row['device_id'],
            (int) $row['fingerprint_slot'],
            (string) $row['employee_id'],
            (int) $row['template_format']
        )
    );
    if (!is_string($template) || !hash_equals((string) $row['template_sha256'], hash('sha256', $template))) {
        throw new RuntimeException('Fingerprint template failed authentication or integrity verification');
    }
    return $template;
}

function fingerprint_template_replace_slot(array $slots, int $oldSlot, int $newSlot): array {
    $updated = [];
    $replaced = false;
    foreach ($slots as $slot) {
        if ((int) $slot === $oldSlot) {
            $updated[] = $newSlot;
            $replaced = true;
        } else {
            $updated[] = (int) $slot;
        }
    }
    if (!$replaced) $updated[] = $newSlot;
    return array_values(array_unique($updated));
}

function fingerprint_template_move_slot_references(PDO $pdo, string $employeeId, int $oldSlot, int $newSlot): void {
    $stmt = $pdo->prepare('SELECT fingerprint_slot, fingerprint_slots FROM employees WHERE id=? FOR UPDATE');
    $stmt->execute([$employeeId]);
    $employee = $stmt->fetch();
    if ($employee) {
        $slots = json_decode((string) ($employee['fingerprint_slots'] ?? '[]'), true);
        if (!is_array($slots)) $slots = [];
        $primarySlot = (int) ($employee['fingerprint_slot'] ?? 0);
        $updatedSlots = fingerprint_template_replace_slot($slots, $oldSlot, $newSlot);
        $stmt = $pdo->prepare('UPDATE employees SET fingerprint_slot=?, fingerprint_slots=? WHERE id=?');
        $stmt->execute([
            $primarySlot === $oldSlot ? $newSlot : $primarySlot,
            json_encode($updatedSlots, JSON_THROW_ON_ERROR),
            $employeeId,
        ]);
    }

    $stmt = $pdo->prepare('SELECT phone, fingerprint_slots FROM admins WHERE fingerprint_employee_id=? FOR UPDATE');
    $stmt->execute([$employeeId]);
    $admins = $stmt->fetchAll();
    foreach ($admins as $admin) {
        $slots = json_decode((string) ($admin['fingerprint_slots'] ?? '[]'), true);
        if (!is_array($slots)) $slots = [];
        $updatedSlots = fingerprint_template_replace_slot($slots, $oldSlot, $newSlot);
        $stmt = $pdo->prepare('UPDATE admins SET fingerprint_slots=? WHERE phone=?');
        $stmt->execute([json_encode($updatedSlots, JSON_THROW_ON_ERROR), $admin['phone']]);
    }
}

function fingerprint_template_relocate_conflict(PDO $pdo, string $deviceId, array $row, string $occupiedBitmap): int {
    if (!preg_match('/^[a-f0-9]{32}$/i', $occupiedBitmap)) {
        throw new RuntimeException('Fingerprint slot conflict requires a valid occupied-slot bitmap from the device');
    }

    $occupiedBytes = hex2bin($occupiedBitmap);
    $stmt = $pdo->prepare('SELECT fingerprint_slot FROM fingerprint_templates WHERE device_id=? FOR UPDATE');
    $stmt->execute([$deviceId]);
    $databaseSlots = array_fill_keys(array_map('intval', $stmt->fetchAll(PDO::FETCH_COLUMN)), true);
    $newSlot = 0;
    for ($candidate = 1; $candidate < 128; $candidate++) {
        $bitIndex = $candidate - 1;
        $isOccupiedOnDevice = (ord($occupiedBytes[intdiv($bitIndex, 8)]) & (1 << ($bitIndex % 8))) !== 0;
        if (!$isOccupiedOnDevice && !isset($databaseSlots[$candidate])) {
            $newSlot = $candidate;
            break;
        }
    }
    if ($newSlot === 0) {
        throw new RuntimeException('No free fingerprint slot is available to preserve the existing template');
    }

    $oldSlot = (int) $row['fingerprint_slot'];
    $employeeId = (string) $row['employee_id'];
    $format = (int) $row['template_format'];
    $template = fingerprint_template_decrypt($row);
    $encrypted = fingerprint_template_encrypt($template, $deviceId, $newSlot, $employeeId, $format);
    $stmt = $pdo->prepare('UPDATE fingerprint_templates
        SET fingerprint_slot=?, template_ciphertext=?, nonce=?, auth_tag=?, updated_at=?
        WHERE device_id=? AND fingerprint_slot=?');
    $stmt->execute([
        $newSlot,
        $encrypted['ciphertext'],
        $encrypted['nonce'],
        $encrypted['tag'],
        now_utc(),
        $deviceId,
        $oldSlot,
    ]);
    fingerprint_template_move_slot_references($pdo, $employeeId, $oldSlot, $newSlot);
    return $newSlot;
}

function fingerprint_template_store(PDO $pdo, string $eventId, string $deviceId, array $payload): void {
    $slot = filter_var($payload['fingerprint_slot'] ?? null, FILTER_VALIDATE_INT);
    $employeeId = $payload['employee_id'] ?? null;
    $name = $payload['name'] ?? null;
    $role = $payload['role'] ?? null;
    $format = filter_var($payload['template_format'] ?? null, FILTER_VALIDATE_INT);
    $encoded = $payload['template_data'] ?? null;
    $template = is_string($encoded) ? base64_decode($encoded, true) : false;
    if ($eventId === '' || $slot === false || $slot < 1 || $slot >= 128
        || !is_string($employeeId) || $employeeId === '' || strlen($employeeId) > 64
        || !is_string($name) || $name === '' || strlen($name) > 40
        || !in_array($role, ['ADMIN', 'AUTHORIZED'], true)
        || $format !== 1 || !is_string($template) || strlen($template) < 32 || strlen($template) > 768) {
        throw new RuntimeException('Invalid fingerprint template backup event');
    }

    $encrypted = fingerprint_template_encrypt($template, $deviceId, $slot, $employeeId, $format);
    $now = now_utc();
    $pdo->beginTransaction();
    try {
        $stmt = $pdo->prepare('SELECT * FROM fingerprint_templates WHERE device_id=? AND fingerprint_slot=? FOR UPDATE');
        $stmt->execute([$deviceId, $slot]);
        $existing = $stmt->fetch();
        if ($existing && (string) $existing['employee_id'] !== $employeeId) {
            fingerprint_template_relocate_conflict(
                $pdo,
                $deviceId,
                $existing,
                (string) ($payload['occupied_slot_bitmap'] ?? '')
            );
        }

        $stmt = $pdo->prepare(
            'INSERT INTO fingerprint_templates
                (device_id,fingerprint_slot,employee_id,employee_name,employee_role,employee_active,template_format,template_sha256,template_ciphertext,nonce,auth_tag,created_at,updated_at)
             VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)
             ON DUPLICATE KEY UPDATE employee_id=VALUES(employee_id), employee_name=VALUES(employee_name),
                employee_role=VALUES(employee_role), employee_active=VALUES(employee_active),
                template_format=VALUES(template_format), template_sha256=VALUES(template_sha256),
                template_ciphertext=VALUES(template_ciphertext), nonce=VALUES(nonce), auth_tag=VALUES(auth_tag), updated_at=VALUES(updated_at)'
        );
        $stmt->execute([
            $deviceId, $slot, $employeeId, $name, $role, !empty($payload['active']) ? 1 : 0,
            $format, hash('sha256', $template), $encrypted['ciphertext'], $encrypted['nonce'],
            $encrypted['tag'], $now, $now,
        ]);
        $stmt = $pdo->prepare('INSERT IGNORE INTO fingerprint_template_events (event_id,device_id,event_type,processed_at) VALUES (?,?,?,?)');
        $stmt->execute([$eventId, $deviceId, 'fingerprint_template_backup', $now]);
        $pdo->commit();
    } catch (Throwable $e) {
        if ($pdo->inTransaction()) $pdo->rollBack();
        throw $e;
    }
}

function fingerprint_template_record_event(PDO $pdo, string $eventId, string $deviceId, string $eventType): void {
    $stmt = $pdo->prepare('INSERT IGNORE INTO fingerprint_template_events (event_id,device_id,event_type,processed_at) VALUES (?,?,?,?)');
    $stmt->execute([$eventId, $deviceId, $eventType, now_utc()]);
}