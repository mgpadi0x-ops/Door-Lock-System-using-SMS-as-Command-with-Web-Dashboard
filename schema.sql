-- schema.sql
--
-- MySQL/MariaDB schema for the door lock dashboard, ported from the
-- original SQLite schema in config/db.js. Run this once against a fresh
-- database before first use:
--
--   phpMyAdmin: create a database (e.g. "door_lock"), open its Import
--   tab, choose this file, click Go.
--
--   or from a terminal:
--     C:\xampp\mysql\bin\mysql -u root door_lock < schema.sql
--
-- Timestamps are stored as plain DATETIME and always written by the PHP
-- app in UTC (see now_utc() in config.php) rather than relying on MySQL's
-- own default/timezone, so behavior matches the original SQLite version
-- (whose datetime('now') is always UTC) regardless of how the MySQL
-- server itself is configured.

CREATE TABLE IF NOT EXISTS employees (
  id          VARCHAR(64) PRIMARY KEY,               -- internal key sent with the fingerprint enrollment command
  name        VARCHAR(255) NOT NULL,
  role        VARCHAR(255) NULL,
  fingerprint_slot INT NULL,
  fingerprint_slots JSON NULL,
  status      ENUM('active','inactive') NOT NULL DEFAULT 'active',
  created_at  DATETIME NOT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS fingerprint_templates (
  device_id          VARCHAR(64) NOT NULL,
  fingerprint_slot   INT NOT NULL,
  employee_id        VARCHAR(64) NOT NULL,
  employee_name      VARCHAR(40) NOT NULL,
  employee_role      ENUM('ADMIN','AUTHORIZED') NOT NULL,
  employee_active    TINYINT(1) NOT NULL DEFAULT 1,
  template_format    SMALLINT NOT NULL DEFAULT 1,
  template_sha256    CHAR(64) NOT NULL,
  template_revision  CHAR(64) NOT NULL DEFAULT '',
  template_ciphertext MEDIUMBLOB NOT NULL,
  nonce              BINARY(12) NOT NULL,
  auth_tag           BINARY(16) NOT NULL,
  last_restored_at   DATETIME NULL,
  restore_error      VARCHAR(255) NULL,
  created_at         DATETIME NOT NULL,
  updated_at         DATETIME NOT NULL,
  PRIMARY KEY (device_id, fingerprint_slot),
  INDEX idx_fingerprint_templates_employee (device_id, employee_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS fingerprint_template_events (
  event_id     VARCHAR(128) PRIMARY KEY,
  device_id    VARCHAR(64) NOT NULL,
  event_type   VARCHAR(40) NOT NULL,
  processed_at DATETIME NOT NULL,
  INDEX idx_fingerprint_template_events_device (device_id, processed_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS employee_enrollments (
  enrollment_id VARCHAR(64) PRIMARY KEY,
  employee_id   VARCHAR(64) NOT NULL UNIQUE,
  name          VARCHAR(255) NOT NULL,
  role          VARCHAR(255) NULL,
  status        ENUM('pending','completed','failed') NOT NULL DEFAULT 'pending',
  created_at    DATETIME NOT NULL,
  completed_at  DATETIME NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS admins (
  phone          VARCHAR(32) PRIMARY KEY,             -- SMS admin number, E.164 format e.g. +15551234567
  name           VARCHAR(255) NULL,
  username       VARCHAR(255) NULL UNIQUE,            -- dashboard login username (null = SMS-only admin)
  password_hash  VARCHAR(255) NULL,                   -- bcrypt hash (null until dashboard access is set up)
  mfa_secret     VARCHAR(255) NULL,                   -- base32 TOTP secret, set once MFA enrollment is confirmed
  token_version  INT NOT NULL DEFAULT 0,              -- increment to revoke all existing JWTs
  added_by       VARCHAR(32) NULL,                    -- phone of the admin who added this one (null for the seed admin)
  added_at       DATETIME NOT NULL,
  fingerprint_status ENUM('not_enrolled','pending','enrolled','failed') NOT NULL DEFAULT 'not_enrolled',
  fingerprint_employee_id VARCHAR(64) NULL,
  fingerprint_slots JSON NULL,
  fingerprint_enrolled_at DATETIME NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS admin_enrollment_requests (
  request_id     VARCHAR(128) PRIMARY KEY,
  device_id      VARCHAR(64) NOT NULL,
  admin_phone    VARCHAR(32) NOT NULL,
  admin_name     VARCHAR(80) NOT NULL,
  command_raw    VARCHAR(512) NOT NULL,
  employee_id    VARCHAR(64) NULL,
  status         ENUM('approved','rejected','completed','failed') NOT NULL,
  reason         VARCHAR(255) NULL,
  created_at     DATETIME NOT NULL,
  updated_at     DATETIME NOT NULL,
  INDEX idx_admin_enrollment_phone (admin_phone, created_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS access_log (
  id                INT AUTO_INCREMENT PRIMARY KEY,
  event_id          VARCHAR(128) NULL UNIQUE,         -- device-generated ID; used to de-dupe offline-queue replays
  event_type        ENUM('fingerprint','sms_command','key_override','guest_access','dashboard_command') NOT NULL,
  employee_id       VARCHAR(64) NULL,                 -- intentionally NOT a foreign key: an audit row must still
                                                        -- write even if this employee was later deleted from the
                                                        -- dashboard. Join to employees at query time instead.
  admin_phone       VARCHAR(32) NULL,
  mode              VARCHAR(32) NULL,
  detail            TEXT NULL,                        -- free text: rejection reason, command text, notes
  device_id         VARCHAR(64) NOT NULL,
  device_timestamp  VARCHAR(64) NULL,                  -- when the device says it happened
  synced_at         DATETIME NOT NULL,                 -- when the backend recorded it
  source            VARCHAR(32) NULL,
  actor_type        VARCHAR(32) NULL,
  actor_id          VARCHAR(64) NULL,
  actor_phone       VARCHAR(32) NULL,
  INDEX idx_access_log_device (device_id, synced_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS sms_log (
  id                INT AUTO_INCREMENT PRIMARY KEY,
  event_id          VARCHAR(128) NULL UNIQUE,
  from_phone        VARCHAR(32) NOT NULL,
  command_raw       VARCHAR(512) NOT NULL,
  accepted          TINYINT(1) NOT NULL,               -- 0 or 1
  reason            VARCHAR(255) NULL,
  device_id         VARCHAR(64) NOT NULL,
  device_timestamp  VARCHAR(64) NULL,
  synced_at         DATETIME NOT NULL,
  source            VARCHAR(32) NULL,
  actor_type        VARCHAR(32) NULL,
  actor_id          VARCHAR(64) NULL,
  actor_phone       VARCHAR(32) NULL,
  INDEX idx_sms_log_device (device_id, synced_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS device_status (
  device_id     VARCHAR(64) PRIMARY KEY,
  lock_state    VARCHAR(32) NOT NULL DEFAULT 'UNKNOWN',
  battery       INT NULL,
  mode          ENUM('LOCK','UNLOCK','ADMIN','AUTHORIZED','GUEST') NOT NULL DEFAULT 'AUTHORIZED',
  guest_until   VARCHAR(64) NULL,                      -- ISO timestamp guest window ends; null outside GUEST mode
  guest_schedule JSON NULL,
  connectivity  VARCHAR(16) DEFAULT 'unknown',
  last_seen     DATETIME NULL,
  last_synced   DATETIME NULL,
  queue_depth   INT DEFAULT 0
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS auth_login_attempts (
  id            BIGINT AUTO_INCREMENT PRIMARY KEY,
  identifier    VARCHAR(255) NOT NULL,
  succeeded     TINYINT(1) NOT NULL DEFAULT 0,
  attempted_at  DATETIME NOT NULL,
  INDEX idx_auth_attempts (identifier, attempted_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS device_commands (
  command_id       VARCHAR(64) PRIMARY KEY,
  device_id        VARCHAR(100) NOT NULL,
  command_code     VARCHAR(32) NOT NULL,
  payload          JSON NOT NULL,
  status           ENUM('pending','confirmed','rejected','failed','timed_out') NOT NULL DEFAULT 'pending',
  requested_by     VARCHAR(100) NULL,
  requested_at     DATETIME NOT NULL,
  acknowledged_at  DATETIME NULL,
  failure_reason   VARCHAR(255) NULL,
  INDEX idx_device_commands_device (device_id, requested_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
