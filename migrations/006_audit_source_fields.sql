-- Bring existing audit tables up to date with schema.sql.
-- Use metadata checks for MySQL/MariaDB versions without ADD COLUMN IF NOT EXISTS.

SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'access_log' AND column_name = 'source'
);
SET @migration_sql := IF(@column_exists = 0,
  'ALTER TABLE access_log ADD COLUMN source VARCHAR(32) NULL AFTER synced_at',
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;

SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'sms_log' AND column_name = 'source'
);
SET @migration_sql := IF(@column_exists = 0,
  'ALTER TABLE sms_log ADD COLUMN source VARCHAR(32) NULL AFTER synced_at',
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;