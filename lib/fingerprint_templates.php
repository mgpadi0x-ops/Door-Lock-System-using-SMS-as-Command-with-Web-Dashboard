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