-- MySQL/MariaDB-compatible, idempotent column checks.
SET @col_exists := (
  SELECT COUNT(*)
  FROM information_schema.columns
  WHERE table_schema = DATABASE()
    AND table_name = 'admins'
    AND column_name = 'fingerprint_status'
);
SET @sql := IF(@col_exists = 0,
  'ALTER TABLE admins ADD COLUMN fingerprint_status ENUM(\'not_enrolled\',\'pending\',\'enrolled\',\'failed\') NOT NULL DEFAULT \'not_enrolled\'',
  'SELECT 1'
);
PREPARE stmt FROM @sql;
EXECUTE stmt;
DEALLOCATE PREPARE stmt;

SET @col_exists := (
  SELECT COUNT(*)
  FROM information_schema.columns
  WHERE table_schema = DATABASE()
    AND table_name = 'admins'
    AND column_name = 'fingerprint_employee_id'
);
SET @sql := IF(@col_exists = 0,
  'ALTER TABLE admins ADD COLUMN fingerprint_employee_id VARCHAR(64) NULL',
  'SELECT 1'
);
PREPARE stmt FROM @sql;
EXECUTE stmt;
DEALLOCATE PREPARE stmt;

SET @col_exists := (
  SELECT COUNT(*)
  FROM information_schema.columns
  WHERE table_schema = DATABASE()
    AND table_name = 'admins'
    AND column_name = 'fingerprint_slots'
);
SET @sql := IF(@col_exists = 0,
  'ALTER TABLE admins ADD COLUMN fingerprint_slots JSON NULL',
  'SELECT 1'
);
PREPARE stmt FROM @sql;
EXECUTE stmt;
DEALLOCATE PREPARE stmt;

SET @col_exists := (
  SELECT COUNT(*)
  FROM information_schema.columns
  WHERE table_schema = DATABASE()
    AND table_name = 'admins'
    AND column_name = 'fingerprint_enrolled_at'
);
SET @sql := IF(@col_exists = 0,
  'ALTER TABLE admins ADD COLUMN fingerprint_enrolled_at DATETIME NULL',
  'SELECT 1'
);
PREPARE stmt FROM @sql;
EXECUTE stmt;
DEALLOCATE PREPARE stmt;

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