<?php
// config.php
//
// Bootstraps the PHP port: loads .env, opens the MySQL connection, and
// provides the small helpers used throughout api/*.php and
// mqtt_listener.php. This is the PHP equivalent of the Node version's
// config/db.js plus the shared bits of server.js and middleware/auth.js.

// --- .env loading ---------------------------------------------------------
function load_env(string $path): void {
    if (!is_file($path)) {
        return;
    }
    $lines = file($path, FILE_IGNORE_NEW_LINES | FILE_SKIP_EMPTY_LINES);
    if ($lines === false) {
        return;
    }
    foreach ($lines as $line) {
        $line = trim($line);
        if ($line === '' || $line[0] === '#') {
            continue;
        }
        $pos = strpos($line, '=');
        if ($pos === false) {
            continue;
        }
        $key = trim(substr($line, 0, $pos));
        $value = trim(substr($line, $pos + 1));
        $len = strlen($value);
        if ($len >= 2 && (
            ($value[0] === '"' && $value[$len - 1] === '"') ||
            ($value[0] === "'" && $value[$len - 1] === "'")
        )) {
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
    // Fail loudly rather than silently signing tokens with an empty
    // secret — matches why the original README insists on a real value.
    http_response_code(500);
    header('Content-Type: application/json');
    echo json_encode(['error' => 'Server misconfigured: JWT_SECRET is not set in .env']);
    exit;
}

// --- Time helper (UTC, to match the original SQLite datetime('now')) -----
function now_utc(): string {
    return gmdate('Y-m-d H:i:s');
}

function parse_duration_to_seconds($value, int $default): int {
    if ($value === null || $value === '') {
        return $default;
    }
    if (is_numeric($value)) {
        return (int) $value;
    }
    if (preg_match('/^(\d+)\s*([smhd])$/i', trim((string) $value), $m)) {
        $num = (int) $m[1];
        switch (strtolower($m[2])) {
            case 's': return $num;
            case 'm': return $num * 60;
            case 'h': return $num * 3600;
            case 'd': return $num * 86400;
        }
    }
    return $default;
}

function jwt_expires_in_seconds(): int {
    return parse_duration_to_seconds(env('JWT_EXPIRES_IN', '8h'), 8 * 3600);
}

// --- Database --------------------------------------------------------------
function get_db(): PDO {
    static $pdo = null;
    if ($pdo !== null) {
        return $pdo;
    }

    $host = env('DB_HOST', 'centerbeam.proxy.rlwy.net');
    $port = env('DB_PORT', '59736');
    $name = env('DB_NAME', 'railway');
    $user = env('DB_USER', 'root');
    $pass = env('DB_PASS', 'LGmXRnyfVgKQDDayHQmsxUTNdoxSGiLz');

    $dsn = "mysql:host={$host};port={$port};dbname={$name};charset=utf8mb4";
    $pdo = new PDO($dsn, $user, $pass, [
        PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
        PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
        PDO::ATTR_EMULATE_PREPARES => false,
    ]);

    seed_first_admin_if_needed($pdo);

    return $pdo;
}

function single_device_id(PDO $pdo): ?string {
    $configured = env('DEVICE_ID');
    if ($configured) {
        return (string) $configured;
    }

    $row = $pdo->query('SELECT device_id FROM device_status ORDER BY device_id LIMIT 1')->fetch();
    return $row['device_id'] ?? null;
}

// Mirrors config/db.js's first-run seed: if the admins table is empty and
// SEED_ADMIN_* is set in .env, create one admin so there's a way to log
// in at all. This runs on every bootstrap, but the COUNT(*) check makes
// it a no-op the moment an admin exists — same end effect as the Node
// version's "only fires once, at process startup" behavior.
function seed_first_admin_if_needed(PDO $pdo): void {
    $count = (int) $pdo->query('SELECT COUNT(*) AS n FROM admins')->fetch()['n'];
    if ($count > 0) {
        return;
    }

    $username = env('SEED_ADMIN_USERNAME');
    $password = env('SEED_ADMIN_PASSWORD');
    $phone = env('SEED_ADMIN_PHONE');

    if ($username && $password && $phone) {
        $hash = password_hash($password, PASSWORD_BCRYPT, ['cost' => 12]);
        $stmt = $pdo->prepare(
            'INSERT INTO admins (phone, name, username, password_hash, added_by, added_at) VALUES (?, ?, ?, ?, NULL, ?)'
        );
        $stmt->execute([$phone, 'Seed admin', $username, $hash, now_utc()]);
        error_log("[db] Seeded first admin \"{$username}\". Log in and change the password immediately.");
    } else {
        error_log('[db] No admins exist yet and SEED_ADMIN_* vars are not set in .env — you will not be able to log in.');
    }
}

// --- HTTP helpers ------------------------------------------------------------
function json_response($data, int $status = 200): void {
    http_response_code($status);
    header('Content-Type: application/json');
    if ($data !== null) {
        echo json_encode($data);
    }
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
    return $decoded;
}
