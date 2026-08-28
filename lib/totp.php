<?php
// lib/totp.php
//
// Pure-PHP TOTP (RFC 6238) — a small equivalent of the `otplib` npm
// package used by the original Node backend, for the dashboard's MFA
// step. No Composer dependency needed; this is a well-defined, testable
// algorithm (HMAC-SHA1 based HOTP, RFC 4226, evaluated on a 30-second
// time counter).
//
// Before writing this file, the HOTP/TOTP math and the base32 encode/
// decode were both checked against known RFC 6238 test vectors and
// round-trip tests in a throwaway script — see the note in
// README-XAMPP.md if you ever want to re-verify it yourself.

const TOTP_BASE32_ALPHABET = 'ABCDEFGHIJKLMNOPQRSTUVWXYZ234567';

function totp_base32_encode(string $data): string {
    $bits = 0;
    $value = 0;
    $output = '';
    $len = strlen($data);
    for ($i = 0; $i < $len; $i++) {
        $value = ($value << 8) | ord($data[$i]);
        $bits += 8;
        while ($bits >= 5) {
            $output .= TOTP_BASE32_ALPHABET[($value >> ($bits - 5)) & 31];
            $bits -= 5;
        }
    }
    if ($bits > 0) {
        $output .= TOTP_BASE32_ALPHABET[($value << (5 - $bits)) & 31];
    }
    while (strlen($output) % 8 !== 0) {
        $output .= '=';
    }
    return $output;
}

function totp_base32_decode(string $b32): string {
    $b32 = rtrim(strtoupper(trim($b32)), '=');
    $bits = 0;
    $value = 0;
    $output = '';
    $len = strlen($b32);
    for ($i = 0; $i < $len; $i++) {
        $idx = strpos(TOTP_BASE32_ALPHABET, $b32[$i]);
        if ($idx === false) {
            continue; // skip any stray non-alphabet character defensively
        }
        $value = ($value << 5) | $idx;
        $bits += 5;
        if ($bits >= 8) {
            $output .= chr(($value >> ($bits - 8)) & 0xFF);
            $bits -= 8;
        }
    }
    return $output;
}

/** Generates a new random base32 secret (20 bytes, the usual TOTP length). */
function totp_generate_secret(int $byteLength = 20): string {
    return totp_base32_encode(random_bytes($byteLength));
}

/** RFC 4226 HOTP over a 64-bit big-endian counter, SHA-1, truncated to $digits. */
function totp_hotp(string $keyBytes, int $counter, int $digits = 6): string {
    // Pack the counter as an 8-byte big-endian integer (two 32-bit halves).
    $counterBytes = pack('N2', ($counter >> 32) & 0xFFFFFFFF, $counter & 0xFFFFFFFF);
    $hash = hash_hmac('sha1', $counterBytes, $keyBytes, true);

    $offset = ord($hash[19]) & 0x0F;
    $binary = ((ord($hash[$offset]) & 0x7F) << 24)
            | ((ord($hash[$offset + 1]) & 0xFF) << 16)
            | ((ord($hash[$offset + 2]) & 0xFF) << 8)
            | (ord($hash[$offset + 3]) & 0xFF);

    $otp = $binary % (10 ** $digits);
    return str_pad((string) $otp, $digits, '0', STR_PAD_LEFT);
}

function totp_generate(string $base32Secret, ?int $timestamp = null, int $step = 30, int $digits = 6): string {
    $timestamp = $timestamp ?? time();
    $counter = intdiv($timestamp, $step);
    return totp_hotp(totp_base32_decode($base32Secret), $counter, $digits);
}

/**
 * Verifies a 6-digit code against a base32 secret, allowing +-1 step
 * (30s) of clock drift — the standard tolerance most authenticator apps
 * and server libraries use by default.
 */
function totp_verify(?string $code, ?string $base32Secret, int $step = 30, int $digits = 6, int $window = 1): bool {
    if (!$code || !$base32Secret) {
        return false;
    }
    $code = trim($code);
    if (!preg_match('/^\d{' . $digits . '}$/', $code)) {
        return false;
    }

    $now = time();
    for ($errorWindow = -$window; $errorWindow <= $window; $errorWindow++) {
        $candidate = totp_generate($base32Secret, $now + ($errorWindow * $step), $step, $digits);
        if (hash_equals($candidate, $code)) {
            return true;
        }
    }
    return false;
}

/** Builds the otpauth:// URL an authenticator app scans/imports. */
function totp_key_uri(string $username, string $issuer, string $secret): string {
    $label = rawurlencode($issuer) . ':' . rawurlencode($username);
    $query = http_build_query([
        'secret' => $secret,
        'issuer' => $issuer,
        'algorithm' => 'SHA1',
        'digits' => 6,
        'period' => 30,
    ]);
    return "otpauth://totp/{$label}?{$query}";
}
