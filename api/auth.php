<?php
// api/auth.php
//
// Single-step login: username+password only — ported from routes/auth.js
// but with the TOTP/MFA step removed. Admin phone numbers are no longer
// used for login verification; they're just contact/SMS-policy data
// managed on the dashboard's Admins page (see api/admins.php). A phone
// number is only ever (re)validated when an admin adds/edits it there.

function auth_login(): void {
    $body = read_json_body();
    $username = $body['username'] ?? null;
    $password = $body['password'] ?? null;
    if (!$username || !$password) {
        json_response(['error' => 'username and password are required'], 400);
    }

    $pdo = get_db();
    $stmt = $pdo->prepare('SELECT * FROM admins WHERE username = ?');
    $stmt->execute([$username]);
    $admin = $stmt->fetch();

    $passwordOk = $admin && $admin['password_hash'] && password_verify($password, $admin['password_hash']);
    if (!$passwordOk) {
        // Same error either way — don't reveal whether the username exists.
        json_response(['error' => 'Invalid username or password'], 401);
    }

    $token = jwt_encode(
        ['username' => $admin['username'], 'phone' => $admin['phone'], 'stage' => 'authenticated'],
        JWT_SECRET,
        jwt_expires_in_seconds()
    );
    json_response(['token' => $token]);
}
