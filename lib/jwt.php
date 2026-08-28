<?php
// lib/jwt.php
//
// Minimal HS256 JWT encode/decode — a pure-PHP equivalent of the
// `jsonwebtoken` npm package used by the original Node backend. No
// Composer dependency needed for this piece; it's a small, well-defined
// algorithm (base64url header + base64url payload, HMAC-SHA256 signature).

function base64url_encode(string $data): string {
    return rtrim(strtr(base64_encode($data), '+/', '-_'), '=');
}

function base64url_decode(string $data): string {
    $remainder = strlen($data) % 4;
    if ($remainder) {
        $data .= str_repeat('=', 4 - $remainder);
    }
    return base64_decode(strtr($data, '-_', '+/'));
}

/**
 * Sign a payload as a JWT. Adds "iat" and "exp" claims automatically,
 * matching jsonwebtoken's `expiresIn` behavior.
 */
function jwt_encode(array $payload, string $secret, int $expiresInSeconds): string {
    $header = ['alg' => 'HS256', 'typ' => 'JWT'];
    $now = time();
    $payload['iat'] = $now;
    $payload['exp'] = $now + $expiresInSeconds;

    $segments = [
        base64url_encode(json_encode($header)),
        base64url_encode(json_encode($payload)),
    ];
    $signingInput = implode('.', $segments);
    $signature = hash_hmac('sha256', $signingInput, $secret, true);
    $segments[] = base64url_encode($signature);

    return implode('.', $segments);
}

/**
 * Verify and decode a JWT. Returns the payload array, or null if the
 * token is malformed, the signature doesn't match, or it has expired.
 */
function jwt_decode(string $token, string $secret): ?array {
    $parts = explode('.', $token);
    if (count($parts) !== 3) {
        return null;
    }
    [$headerB64, $payloadB64, $sigB64] = $parts;

    $signingInput = "{$headerB64}.{$payloadB64}";
    $expectedSig = hash_hmac('sha256', $signingInput, $secret, true);
    $actualSig = base64url_decode($sigB64);

    if (!hash_equals($expectedSig, $actualSig)) {
        return null;
    }

    $payload = json_decode(base64url_decode($payloadB64), true);
    if (!is_array($payload)) {
        return null;
    }
    if (isset($payload['exp']) && time() >= $payload['exp']) {
        return null; // expired
    }

    return $payload;
}
