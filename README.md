# Door Lock Dashboard — PHP + MySQL port (for XAMPP)

This is a port of the original Node.js/Express backend to PHP + MySQL, so
it can run under XAMPP's Apache instead of needing Node.js installed. The
dashboard (`index.html` / `css/` / `js/`) is unchanged except for two
small path fixes described below; every API route, the login flow,
and the MQTT device integration were rewritten to match.

For a practical end-user walkthrough of the dashboard, see [USER_GUIDE.md](USER_GUIDE.md).

## Managed deployment (recommended for production)

XAMPP is useful for local development only. For an internet-facing
deployment without managing a server, use a managed app platform such as
Railway:

1. Create a Railway project and deploy this repository as a web service.
   Railway will use [Dockerfile](Dockerfile), which runs Apache and PHP.
2. Create a second service from the same repository and set its Dockerfile
   path to [Dockerfile.worker](Dockerfile.worker). This service runs
   `mqtt_listener.php` continuously; Railway restarts it after failures.
3. Use a managed MySQL provider (Railway's database service or another
   managed MySQL-compatible provider) and import [schema.sql](schema.sql)
   once using that provider's connection details. Do not expose MySQL
   publicly unless the provider requires it.
4. Add the following variables to **both** Railway services. Use the
   provider's exact names and values; do not commit them to `.env`:
   `DB_HOST`, `DB_PORT`, `DB_NAME`, `DB_USER`, `DB_PASS`,
   `JWT_SECRET`, `JWT_EXPIRES_IN`, `SEED_ADMIN_USERNAME`,
   `SEED_ADMIN_PASSWORD`, `SEED_ADMIN_PHONE`, `DEVICE_ID`,
   `MQTT_HOST`, `MQTT_PORT=8883`, `MQTT_USE_TLS=true`,
  `MQTT_USERNAME`, `MQTT_PASSWORD`, `MQTT_TOPIC_PREFIX`, and
  `FINGERPRINT_TEMPLATE_KEY`.
   Leave certificate-path variables empty when the managed MQTT provider
   uses a publicly trusted certificate. Never copy the local `.env` into
   the deployment.
5. Create a HiveMQ Cloud managed cluster, use its TLS hostname and
   credentials for the `MQTT_*` variables, and grant only the topics the
   dashboard and `front-door` device require.
6. Open the Railway HTTPS URL and verify `/api/health`. Optionally attach
   a domain you control; Railway manages the HTTPS certificate.
7. In [door_lock_config.h](firmware/dLockCode/door_lock_config.h), set
  `MQTT_HOST`, `MQTT_PORT`, `MQTT_USERNAME`, `MQTT_PASSWORD`, and the
  broker CA in `MQTT_CA_CERT`; set `MQTT_TLS_INSECURE` to `false`, then
  reflash the ESP32. Biometric backup and restore are disabled unless
  certificate-verified MQTT is enabled. Enrollment waits for an encrypted
  database backup acknowledgement and rolls back if it cannot be stored.

The managed platform replaces Apache/MySQL/Mosquitto administration, but
the application still needs database backups and external uptime
monitoring. A true always-on worker is normally a paid service; budget
approximately $5/month for the app worker/web service, plus any database
or broker usage beyond free allowances. Free tiers may sleep or omit
background workers and are not suitable for real-time door events.

## What's different from the Node version

- **Database:** MySQL/MariaDB (via XAMPP) instead of the SQLite file.
- **Backend:** plain PHP files under `api/`, running through Apache,
  instead of an Express server you start with `npm start`.
- **MQTT:** this is the one place XAMPP genuinely can't do everything for
  you — see "The MQTT listener" below. Short version: the dashboard
  (login, employee/admin management, viewing logs) works with **just**
  Apache + MySQL running. Live device sync needs one extra always-running
  process, same as it did in the Node version.
- Login, JWT sessions, employee/admin management, mode
  changes, and the access/SMS logs all work the same way they did before.
- This installation is configured for one lock. Set `DEVICE_ID` in `.env` to
  the device's MQTT ID; the dashboard and listener use only that device.

## 1. Prerequisites

- **XAMPP** with Apache and MySQL (or MariaDB) running.
- **[Composer](https://getcomposer.org/)** — only needed for the MQTT
  parts (device commands and the listener). The rest of the dashboard
  works without it.

## 2. Turn on the settings XAMPP needs for this

XAMPP's default Apache config has two things off that this app needs:

1. **`AllowOverride All`** — so the included `.htaccess` files (which
   route `/api/...` requests and protect `.env`) actually take effect.
   Open `C:\xampp\apache\conf\httpd.conf`, find the `<Directory
   "C:/xampp/htdocs">` block, and change `AllowOverride None` to
   `AllowOverride All`.
2. **`mod_rewrite`** — usually already enabled by default. In the same
   file, make sure this line is *not* commented out:
   `LoadModule rewrite_module modules/mod_rewrite.so`

Restart Apache from the XAMPP Control Panel after editing `httpd.conf`.

## 3. Copy the project into htdocs

Drop this whole folder into `C:\xampp\htdocs\`. It works either way:

- **Directly in htdocs** (`C:\xampp\htdocs\index.html` etc.) →
  visit `http://localhost/`
- **In a subfolder** (`C:\xampp\htdocs\door-lock-dashboard\...`) →
  visit `http://localhost/door-lock-dashboard/`

Both work with zero config changes — the frontend and the API both
auto-detect their own base path from the URL.

## 4. Create the database

1. Open `http://localhost/phpmyadmin`.
2. Create a new database, e.g. `door_lock`.
4. Open its **Import** tab, choose `schema.sql` from this project, click
  **Go**. This creates all application tables, including encrypted
  fingerprint-template backups — no seed data yet. For an existing database,
  apply `migrations/001_device_commands_and_modes.sql` and
  `migrations/002_fingerprint_template_backup.sql` and
  `migrations/003_admin_fingerprint_enrollment.sql` and
  `migrations/004_access_log_actor_fields.sql` and
  `migrations/005_device_command_timeout_status.sql` and
  `migrations/006_audit_source_fields.sql` and
  `migrations/007_fingerprint_template_revisions.sql`.

## 5. Configure `.env`

Copy `.env.example` to `.env` in the project root and fill in real
values — same meaning as the original Node `.env`, plus `DB_*` in place
of `DB_PATH`:

```
JWT_SECRET=<a long random string>
DEVICE_ID=front-door
DB_HOST=localhost
DB_NAME=door_lock
DB_USER=root
DB_PASS=
SEED_ADMIN_USERNAME=admin
SEED_ADMIN_PASSWORD=<something you'll change immediately>
SEED_ADMIN_PHONE=+15550000000
FINGERPRINT_TEMPLATE_KEY=<base64-encoded random 32-byte key>
```

Generate the template key once and set the same value for both the web
service and MQTT worker. In PowerShell:

```powershell
$bytes = New-Object byte[] 32
$rng = [Security.Cryptography.RandomNumberGenerator]::Create()
$rng.GetBytes($bytes)
[Convert]::ToBase64String($bytes)
```

Store the key securely and keep a protected backup: losing it makes encrypted
biometric backups unrecoverable. Do not rotate it unless existing templates
are re-encrypted.

The `MQTT_*` values only matter once you're connecting a real device —
see below.

`.env` is blocked from being served directly by `.htaccess` in the
project root, so it's safe to leave it there.

## 6. First login

Visit the site (`http://localhost/` or your subfolder URL). Because the
`admins` table is empty, the first request auto-creates one admin from
`SEED_ADMIN_*` in `.env` (mirrors the original's first-run seed).

Log in with that username/password, or use the admin phone number in place
of the username. If an admin has an MFA secret configured, an authenticator
code is also required. A phone number can recover the dashboard username,
but never reveals or resets a password by itself. Password recovery requires
the admin's configured authenticator code.

## 7. The MQTT listener (only needed for a real device)

Apache can't host a persistent connection — it starts a fresh PHP
process per request and throws it away once the response is sent. So the
piece that stays connected to the MQTT broker and listens for the
device's events has to run as its own always-on process, exactly like it
did in the Node version (`npm start` there was also just "a process that
stays running").

To enable it:

```
composer require php-mqtt/client
F:\xampp\php\php.exe mqtt_listener.php
```

Leave that terminal open. It:
- Subscribes to `<prefix>/+/status` and `<prefix>/+/events` and writes
  what it receives into `device_status`, `access_log`, and `sms_log`.
- Acknowledges each event back to the device so it drops from the
  device's offline-replay queue.

For a real (not just testing) deployment, run it under something that
restarts it if it crashes — e.g. [NSSM](https://nssm.cc/) to install it
as a Windows service.

Two of the dashboard's actions (an on-demand device refresh, and mode
changes like LOCKDOWN/GUEST) also talk to MQTT, but only need a quick
connect-publish-disconnect, so they work directly from the web request —
same `composer require php-mqtt/client` step covers those too. If you
haven't run that yet, those two actions log a warning and no-op instead
of erroring out the whole request.

## Project layout

```
index.html, css/, js/          same dashboard as the Node version
                                (js/api.js: path auto-detection patched in)
api/                            one PHP file per route group, routed
                                 through api/index.php (the router)
config.php                      .env loading, DB connection, JWT/auth
                                 helpers — the PHP equivalent of
                                 config/db.js + middleware/auth.js
lib/jwt.php, lib/totp.php       pure-PHP JWT and TOTP — no Composer
                                 dependency for these two
lib/mqtt.php                    one-shot MQTT publish, used by the API
mqtt_listener.php                the always-running MQTT subscriber
schema.sql                      MySQL schema (import once via phpMyAdmin)
composer.json                   only dependency: php-mqtt/client
```

## ESP32 firmware

The ESP32 firmware is in `firmware/dLockCode/` with one uploadable Arduino
sketch. Open `dLockCode/dLockCode.ino`; Arduino IDE will compile the adjacent
`door_lock_config.h` automatically. The sketch contains clearly labeled
sections for lock state control, durable event storage, fingerprint, GSM, and
MQTT logic.
Install `PubSubClient`, `ArduinoJson`, `ESP32Servo`,
`LiquidCrystal_I2C`, and `Adafruit Fingerprint Sensor` in Arduino IDE or
PlatformIO.

Set the initial Wi-Fi and MQTT broker values in `firmware/dLockCode/door_lock_config.h` through a private build
configuration before flashing. Biometric template backup requires a valid
`MQTT_CA_CERT` and `MQTT_TLS_INSECURE=false`. There is no lock position sensor;
the reported lock state is based on firmware timing and command acknowledgement.
For troubleshooting, open Serial Monitor at **115200 baud** and look for
`FP transfer`, `FP backup`, `FP restore`, and `FP recovery check` messages.
These logs report status codes and byte counts, never template contents.

### Wi-Fi provisioning by SMS

The SIM900A is used as a remote configuration channel; it does not create a
Wi-Fi network. From the configured administrator phone, send:

```text
SETWIFI network-name|network-password
```

The ESP32 stores the credentials in its protected Preferences storage and
restarts its Wi-Fi connection. The password is not echoed in the reply or
serial logs. Use a temporary provisioning password during testing and change
it afterward.

The LCD shows `WIFI NOT SET` until credentials are provisioned, `WIFI
CONNECTING` while the ESP32 retries, and `WIFI CONNECTED` followed by the
local IP address after the router connection succeeds. MQTT uses this Wi-Fi
connection for internet communication; SIM900A remains the SMS command
channel.

When Wi-Fi or MQTT is unavailable, the device continues local fingerprint
access, servo and limit-switch operation, SMS processing, and local mode
handling. Access and SMS events are stored in the ESP32 offline queue and are
sent to the dashboard after reconnection. Dashboard commands cannot reach the
device while it is offline; the dashboard must show them as pending until the
device reconnects, rather than claiming that the physical lock changed.

The selected mode is stored in ESP32 Preferences and restored after reboot.

SMS access is controlled by the dashboard admin phone list. When the list is
empty, any phone can send commands. When one or more phone numbers are assigned
in the dashboard, only those numbers can use SMS commands. The dashboard
synchronizes this policy to the device through retained MQTT configuration.
An admin can enroll their fingerprint by sending `ENROLL Full Name ADMIN` from
their registered phone. The dashboard must already contain the same phone and
name; otherwise the device rejects the request before scanning. Enrollment
status and slots are shown in the Admins table. `ENROLL Full Name AUTHORIZED`
remains for employees; employee records do not store phone numbers.

If the database was created before `lock_state` was added, run this once:

```sql
ALTER TABLE device_status ADD COLUMN lock_state VARCHAR(32) NOT NULL DEFAULT 'UNKNOWN' AFTER device_id;
```

## Troubleshooting

- **Every API call 404s:** almost always `AllowOverride None` still set
  — see step 2.
- **Login works but every other page says "Missing or malformed
  Authorization header":** this is a well-known Apache default (it
  strips the `Authorization` header before PHP sees it) — already worked
  around in `api/.htaccess`, but if you're using a custom vhost instead
  of htdocs' own `.htaccess`, make sure `AllowOverride All` (or the
  equivalent `RewriteCond`/`RewriteRule` pair from `api/.htaccess`)
  applies there too.
- **"Server misconfigured: JWT_SECRET is not set":** `.env` wasn't found
  or `JWT_SECRET` is blank — check it's in the project root (next to
  `config.php`), not inside `api/`.
- **Can't log in at all / no seed admin:** check `SEED_ADMIN_*` was set
  in `.env` *before* the very first request (that's when the seed runs).
  If you already made requests without it set, just add an admin
  directly in phpMyAdmin's `admins` table, or set the vars now and
  delete all rows from `admins` so the seed logic runs again.
