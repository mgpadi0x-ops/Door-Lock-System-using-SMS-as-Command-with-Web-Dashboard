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
  status      ENUM('active','inactive') NOT NULL DEFAULT 'active',
  created_at  DATETIME NOT NULL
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
  added_by       VARCHAR(32) NULL,                    -- phone of the admin who added this one (null for the seed admin)
  added_at       DATETIME NOT NULL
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
  INDEX idx_sms_log_device (device_id, synced_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS device_status (
  device_id     VARCHAR(64) PRIMARY KEY,
  lock_state    VARCHAR(32) NOT NULL DEFAULT 'UNKNOWN',
  battery       INT NULL,
  mode          VARCHAR(32) NOT NULL DEFAULT 'NORMAL',
  guest_until   VARCHAR(64) NULL,                      -- ISO timestamp guest window ends; null outside GUEST mode
  connectivity  VARCHAR(16) DEFAULT 'offline',
  last_seen     DATETIME NULL,
  last_synced   DATETIME NULL,
  queue_depth   INT DEFAULT 0
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
