<?php
// api/auth.php
require_once __DIR__ . '/../lib/totp.php';

function auth_record_attempt(PDO $pdo, string $identifier, bool $succeeded): void {
    $stmt = $pdo->prepare('INSERT INTO auth_login_attempts (identifier, succeeded, attempted_at) VALUES (?, ?, ?)');
    $stmt->execute([$identifier, $succeeded ? 1 : 0, now_utc()]);
}

function auth_is_rate_limited(PDO $pdo, string $identifier): bool {
    $stmt = $pdo->prepare("SELECT COUNT(*) FROM auth_login_attempts
        WHERE identifier = ? AND succeeded = 0 AND attempted_at >= DATE_SUB(UTC_TIMESTAMP(), INTERVAL 15 MINUTE)");
    $stmt->execute([$identifier]);
    return (int) $stmt->fetchColumn() >= 5;
}

function auth_login(): void {
    $body = read_json_body();
    $identifier = trim((string) (($body['username'] ?? '') ?: ($body['phone'] ?? '')));
    $password = $body['password'] ?? null;
    $totp = $body['totp'] ?? null;
    if ($identifier === '' || !$password) {
        json_response(['error' => 'username or phone and password are required'], 400);
    }

    $pdo = get_db();
    $rateKey = strtolower($identifier);
    if (auth_is_rate_limited($pdo, $rateKey)) {
        json_response(['error' => 'Too many failed login attempts. Try again later.'], 429);
    }
    $stmt = $pdo->prepare('SELECT * FROM admins WHERE username = ? OR phone = ? LIMIT 1');
    $stmt->execute([$identifier, $identifier]);
    $admin = $stmt->fetch();

    $passwordOk = $admin && $admin['password_hash'] && password_verify($password, $admin['password_hash']);
    if ($passwordOk && $admin && !empty($admin['mfa_secret']) && !$totp) {
        auth_record_attempt($pdo, $rateKey, false);
        json_response([
            'error' => 'Enter the authenticator code sent to your phone or authenticator app.',
            'code' => 'AUTHENTICATOR_REQUIRED',
        ], 401);
    }
    $mfaOk = !$admin || empty($admin['mfa_secret']) || totp_verify($totp, $admin['mfa_secret']);
    if (!$passwordOk || !$mfaOk) {
        auth_record_attempt($pdo, $rateKey, false);
        json_response(['error' => 'Invalid username or password'], 401);
    }
    auth_record_attempt($pdo, $rateKey, true);

    $token = jwt_encode(
        ['username' => $admin['username'], 'phone' => $admin['phone'], 'token_version' => (int) $admin['token_version'], 'stage' => 'authenticated'],
        JWT_SECRET,
        jwt_expires_in_seconds()
    );
    json_response(['token' => $token]);
}

function auth_recover_username(): void {
    $phone = trim((string) (read_json_body()['phone'] ?? ''));
    if ($phone === '') {
        json_response(['error' => 'phone is required'], 400);
    }
    $stmt = get_db()->prepare('SELECT username FROM admins WHERE phone = ? AND username IS NOT NULL');
    $stmt->execute([$phone]);
    $username = $stmt->fetchColumn();
    if ($username === false) {
        json_response(['error' => 'No dashboard account found for that phone number'], 404);
    }
    json_response(['username' => $username]);
}

function auth_reset_password(): void {
    $body = read_json_body();
    $phone = trim((string) ($body['phone'] ?? ''));
    $password = (string) ($body['password'] ?? '');
    $totp = $body['totp'] ?? null;
    if ($phone === '' || strlen($password) < 12) {
        json_response(['error' => 'phone and a password of at least 12 characters are required'], 400);
    }

    $pdo = get_db();
    $rateKey = 'reset:' . $phone;
    if (auth_is_rate_limited($pdo, $rateKey)) {
        json_response(['error' => 'Too many failed reset attempts. Try again later.'], 429);
    }
    $stmt = $pdo->prepare('SELECT phone, mfa_secret FROM admins WHERE phone = ? AND username IS NOT NULL');
    $stmt->execute([$phone]);
    $admin = $stmt->fetch();
    if (!$admin || empty($admin['mfa_secret']) || !totp_verify($totp, $admin['mfa_secret'])) {
        auth_record_attempt($pdo, $rateKey, false);
        json_response(['error' => 'Phone recovery requires a valid authenticator code'], 401);
    }

    $stmt = $pdo->prepare('UPDATE admins SET password_hash = ?, token_version = token_version + 1 WHERE phone = ?');
    $stmt->execute([password_hash($password, PASSWORD_BCRYPT, ['cost' => 12]), $phone]);
    auth_record_attempt($pdo, $rateKey, true);
    json_response(null, 204);
}

function auth_logout(array $admin): void {
    $stmt = get_db()->prepare('UPDATE admins SET token_version = token_version + 1 WHERE phone = ?');
    $stmt->execute([$admin['phone']]);
    json_response(null, 204);
}
