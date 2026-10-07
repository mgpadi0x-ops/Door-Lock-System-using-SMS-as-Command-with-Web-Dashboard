-- Apply to an existing installation after backing up the database.
UPDATE device_status SET mode = 'LOCK' WHERE mode IN ('NORMAL', 'LOCKDOWN', 'MAINTENANCE');
ALTER TABLE device_status MODIFY mode ENUM('LOCK','UNLOCK','ADMIN','AUTHORIZED','GUEST')
  NOT NULL DEFAULT 'LOCK';
ALTER TABLE device_status ADD COLUMN IF NOT EXISTS guest_schedule JSON NULL AFTER guest_until;
CREATE TABLE IF NOT EXISTS device_commands (
  command_id VARCHAR(64) PRIMARY KEY, device_id VARCHAR(100) NOT NULL,
  command_code VARCHAR(32) NOT NULL, payload JSON NOT NULL,
  status ENUM('pending','confirmed','rejected','failed','timed_out') NOT NULL DEFAULT 'pending',
  requested_by VARCHAR(100), requested_at DATETIME NOT NULL,
  acknowledged_at DATETIME NULL, failure_reason VARCHAR(255),
  INDEX(device_id,requested_at)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
