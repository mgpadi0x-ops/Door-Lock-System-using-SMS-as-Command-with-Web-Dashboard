<?php

function load_env(string $path): void {
    if (!is_file($path)) return;
    $lines = file($path, FILE_IGNORE_NEW_LINES | FILE_SKIP_EMPTY_LINES);
    if ($lines === false) return;
    foreach ($lines as $line) {
        $line = trim($line);
        if ($line === '' || $line[0] === '#') continue;
        $pos = strpos($line, '=');
        if ($pos === false) continue;
        $key = trim(substr($line, 0, $pos));
        $value = trim(substr($line, $pos + 1));
        $length = strlen($value);
        if ($length >= 2 && (($value[0] === '"' && $value[$length - 1] === '"') || ($value[0] === "'" && $value[$length - 1] === "'"))) {
            $value = substr($value, 1, -1);
        }
        if (getenv($key) === false) {
            putenv("{$key}={$value}");
            $_ENV[$key] = $value;
        }
    }
}

function env(string $key, $default = null) {
    $value = $_ENV[$key] ?? getenv($key);
    return ($value === false || $value === null || $value === '') ? $default : $value;
}

load_env(__DIR__ . '/.env');
require_once __DIR__ . '/lib/jwt.php';

define('JWT_SECRET', (string) env('JWT_SECRET', ''));
if (JWT_SECRET === '') {
    http_response_code(500);
    header('Content-Type: application/json');
    echo json_encode(['error' => 'Server misconfigured: JWT_SECRET is not set in .env']);
    exit;
}

function now_utc(): string { return gmdate('Y-m-d H:i:s'); }

function parse_duration_to_seconds($value, int $default): int {
    if ($value === null || $value === '') return $default;
    if (is_numeric($value)) return (int) $value;
    if (preg_match('/^(\d+)\s*([smhd])$/i', trim((string) $value), $matches)) {
        $number = (int) $matches[1];
        switch (strtolower($matches[2])) {
            case 's': return $number;
            case 'm': return $number * 60;
            case 'h': return $number * 3600;
            case 'd': return $number * 86400;
        }
    }
    return $default;
}

function jwt_expires_in_seconds(): int {
    return parse_duration_to_seconds(env('JWT_EXPIRES_IN', '8h'), 8 * 3600);
}

function get_db(): PDO {
    static $pdo = null;
    if (!empty($GLOBALS['_pdo_reset'])) {
        $pdo = null;
        unset($GLOBALS['_pdo_reset']);
    }
    if ($pdo !== null) return $pdo;
    $dsn = 'mysql:host=' . env('DB_HOST', 'localhost') . ';port=' . env('DB_PORT', '3306') .
        ';dbname=' . env('DB_NAME', '') . ';charset=utf8mb4';
    $pdo = new PDO($dsn, env('DB_USER', ''), env('DB_PASS', ''), [
        PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
        PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
        PDO::ATTR_EMULATE_PREPARES => false,
        PDO::ATTR_TIMEOUT => 5,
    ]);
    return $pdo;
}

function single_device_id(PDO $pdo): ?string {
    $configured = env('DEVICE_ID');
    if ($configured) return (string) $configured;
    $row = $pdo->query('SELECT device_id FROM device_status ORDER BY device_id LIMIT 1')->fetch();
    return $row['device_id'] ?? null;
}

function json_response($data, int $status = 200): void {
    http_response_code($status);
    header('Content-Type: application/json');
    if ($data !== null) echo json_encode($data);
    exit;
}

function read_json_body(): array {
    $raw = file_get_contents('php://input');
    if ($raw === false || $raw === '') {
        return [];
    }
    $decoded = json_decode($raw, true);
    return is_array($decoded) ? $decoded : [];
}

function get_bearer_token(): ?string {
    $header = '';
    if (function_exists('getallheaders')) {
        foreach (getallheaders() as $k => $v) {
            if (strtolower($k) === 'authorization') {
                $header = $v;
                break;
            }
        }
    }
    if ($header === '' && isset($_SERVER['HTTP_AUTHORIZATION'])) {
        $header = $_SERVER['HTTP_AUTHORIZATION'];
    }
    if ($header === '') {
        return null;
    }
    $parts = explode(' ', $header, 2);
    if (count($parts) !== 2 || $parts[0] !== 'Bearer' || $parts[1] === '') {
        return null;
    }
    return $parts[1];
}

/**
 * Equivalent of middleware/auth.js's requireAuth. Call at the top of any
 * handler that needs a logged-in admin. Returns the decoded JWT payload
 * (username, phone, stage) or halts the request with a 401 JSON error.
 */
function require_auth(): array {
    $token = get_bearer_token();
    if ($token === null) {
        json_response(['error' => 'Missing or malformed Authorization header'], 401);
    }
    $decoded = jwt_decode($token, JWT_SECRET);
    if ($decoded === null) {
        json_response(['error' => 'Invalid or expired token'], 401);
    }
    if (empty($decoded['phone']) || !isset($decoded['token_version'])) {
        json_response(['error' => 'Invalid or expired token'], 401);
    }
    $stmt = get_db()->prepare('SELECT phone, username, token_version FROM admins WHERE phone = ?');
    $stmt->execute([$decoded['phone']]);
    $admin = $stmt->fetch();
    if (!$admin || (int) $admin['token_version'] !== (int) $decoded['token_version']) {
        json_response(['error' => 'Invalid or revoked token'], 401);
    }
    return $decoded;
}
