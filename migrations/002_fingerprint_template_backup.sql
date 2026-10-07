CREATE TABLE IF NOT EXISTS fingerprint_templates (
  device_id           VARCHAR(64) NOT NULL,
  fingerprint_slot    INT NOT NULL,
  employee_id         VARCHAR(64) NOT NULL,
  employee_name       VARCHAR(40) NOT NULL,
  employee_role       ENUM('ADMIN','AUTHORIZED') NOT NULL,
  employee_active     TINYINT(1) NOT NULL DEFAULT 1,
  template_format     SMALLINT NOT NULL DEFAULT 1,
  template_sha256     CHAR(64) NOT NULL,
  template_ciphertext MEDIUMBLOB NOT NULL,
  nonce               BINARY(12) NOT NULL,
  auth_tag            BINARY(16) NOT NULL,
  last_restored_at    DATETIME NULL,
  restore_error       VARCHAR(255) NULL,
  created_at          DATETIME NOT NULL,
  updated_at          DATETIME NOT NULL,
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