<?php
// api/index.php
//
// Front controller for the API. api/.htaccess routes every request under
// /api/ that isn't a real file to here, and this dispatches based on the
// path segments after the api/ mount point — the PHP equivalent of how
// server.js wires up Express routers. Works whether the project sits at
// the XAMPP docroot or in a subfolder (see how $apiDir is derived below).

require_once __DIR__ . '/../config.php';
require_once __DIR__ . '/auth.php';
require_once __DIR__ . '/employees.php';
require_once __DIR__ . '/admins.php';
require_once __DIR__ . '/access_log.php';
require_once __DIR__ . '/sms_log.php';
require_once __DIR__ . '/devices.php';
require_once __DIR__ . '/commands.php';

// The URL directory this script itself lives in, e.g. "/api" (docroot
// install) or "/door-lock-dashboard/api" (subfolder install).
$apiDir = str_replace('\\', '/', dirname($_SERVER['SCRIPT_NAME']));

$requestPath = parse_url($_SERVER['REQUEST_URI'], PHP_URL_PATH);
$relative = (strpos($requestPath, $apiDir) === 0) ? substr($requestPath, strlen($apiDir)) : '';
$relative = '/' . trim($relative, '/');

$segments = array_values(array_filter(explode('/', $relative), function ($s) {
    return $s !== '';
}));
// parse_url() does not decode percent-encoding, but the frontend builds
// IDs with encodeURIComponent() (e.g. an admin phone "+1555..." becomes
// "%2B1555..." in the URL) — decode each segment to match, the same way
// Express automatically decodes req.params.
$segments = array_map('rawurldecode', $segments);
$method = $_SERVER['REQUEST_METHOD'];
$resource = $segments[0] ?? '';

try {
    if ($resource === 'health' && $method === 'GET') {
        json_response(['status' => 'ok', 'time' => gmdate('c')]);
    }

    if ($resource === 'auth') {
        $action = $segments[1] ?? '';
        if ($method === 'POST' && $action === 'login') {
            auth_login();
        }
        if ($method === 'POST' && $action === 'recover-username') {
            auth_recover_username();
        }
        if ($method === 'POST' && $action === 'logout') {
            auth_logout(require_auth());
        }
        json_response(['error' => 'Not found'], 404);
    }

    if ($resource === 'employees') {
        $employeeAdmin = require_auth();
        $id = $segments[1] ?? null;
        if ($method === 'GET' && $id === null) {
            employees_list();
        }
        if ($method === 'GET' && $id !== null) {
            employees_get($id);
        }
        if ($method === 'POST' && $id === null) {
            employees_create();
        }
        if ($method === 'PATCH' && $id !== null) {
            employees_update($id);
        }
        if ($method === 'DELETE' && $id !== null) {
            employees_delete($id, $employeeAdmin);
        }
        json_response(['error' => 'Not found'], 404);
    }

    if ($resource === 'admins') {
        $admin = require_auth();
        $phone = $segments[1] ?? null;
        if ($method === 'GET' && $phone === null) {
            admins_list();
        }
        if ($method === 'POST' && $phone === null) {
            admins_create($admin);
        }
        if ($method === 'PATCH' && $phone !== null) {
            admins_update($phone, $admin);
        }
        if ($method === 'POST' && $phone !== null && ($segments[2] ?? null) === 'fingerprint-reconcile') {
            admins_reconcile_fingerprint($phone, $admin);
        }
        if ($method === 'DELETE' && $phone !== null) {
            admins_delete($phone, $admin);
        }
        json_response(['error' => 'Not found'], 404);
    }

    if ($resource === 'access-log') {
        require_auth();
        if ($method === 'GET') {
            access_log_list();
        }
        json_response(['error' => 'Not found'], 404);
    }

    if ($resource === 'sms-log') {
        require_auth();
        if ($method === 'GET') {
            sms_log_list();
        }
        json_response(['error' => 'Not found'], 404);
    }

    if ($resource === 'devices') {
        $admin = require_auth();
        $id = $segments[1] ?? null;
        $action = $segments[2] ?? null;
        if ($method === 'GET' && $id === null) {
            devices_list();
        }
        if ($method === 'GET' && $id !== null && $action === null) {
            devices_get($id);
        }
        if ($method === 'POST' && $id !== null && $action === 'refresh') {
            devices_refresh($id, $admin);
        }
        if ($method === 'POST' && $id !== null && $action === 'mode') {
            devices_set_mode($id, $admin);
        }
        if ($method === 'GET' && $id !== null && $action === 'commands' && isset($segments[3])) {
            devices_command_status($id, $segments[3]);
        }
        json_response(['error' => 'Not found'], 404);
    }

    json_response(['error' => 'Not found'], 404);
} catch (\Throwable $e) {
    error_log('[api] ' . $e->getMessage());
    json_response(['error' => 'Internal server error'], 500);
}
