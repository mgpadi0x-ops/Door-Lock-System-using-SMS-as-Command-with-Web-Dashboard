<?php
// api/admins.php
//
// Manages the admins table. The phone list is also the device SMS policy:
// an empty list means any SMS sender is accepted.

function admins_publish_sms_policy(PDO $pdo): void {
    require_once __DIR__ . '/../lib/mqtt.php';
    $phones = $pdo->query('SELECT phone FROM admins ORDER BY phone')->fetchAll(PDO::FETCH_COLUMN);
    mqtt_publish_command(single_device_id($pdo), ['type' => 'SMS_POLICY', 'phones' => $phones], true);
}

function admins_list(): void {
    $pdo = get_db();
    $admins = $pdo->query(
        'SELECT phone, name, username, added_by, added_at FROM admins ORDER BY added_at'
    )->fetchAll();
    admins_publish_sms_policy($pdo);
    json_response($admins);
}

function admins_create(array $authAdmin): void {
    $body = read_json_body();
    $phone = $body['phone'] ?? null;
    $name = $body['name'] ?? null;
    $username = $body['username'] ?? null;
    $password = $body['password'] ?? null;

    if (!$phone) {
        json_response(['error' => 'phone is required'], 400);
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

    $stmt = $pdo->prepare('SELECT phone, name, username, added_by, added_at FROM admins WHERE phone = ?');
    $stmt->execute([$phone]);
    admins_publish_sms_policy($pdo);
    json_response($stmt->fetch(), 201);
}

function admins_delete(string $phone, array $authAdmin): void {
    $pdo = get_db();
    $stmt = $pdo->prepare('SELECT phone FROM admins WHERE phone = ?');
    $stmt->execute([$phone]);
    if (!$stmt->fetch()) {
        json_response(['error' => 'Admin not found'], 404);
    }

    if ($phone === $authAdmin['phone']) {
        json_response(['error' => "You can't remove your own admin account while logged in as it"], 400);
    }

    $stmt = $pdo->prepare('DELETE FROM admins WHERE phone = ?');
    $stmt->execute([$phone]);
    admins_publish_sms_policy($pdo);
    json_response(null, 204);
}
