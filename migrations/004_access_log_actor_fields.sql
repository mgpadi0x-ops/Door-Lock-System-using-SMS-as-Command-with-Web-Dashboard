-- Bring existing audit tables up to date with schema.sql.
-- The metadata checks keep this migration safe to rerun on MySQL/MariaDB
-- versions that do not support ADD COLUMN IF NOT EXISTS.

SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'access_log' AND column_name = 'actor_type'
);
SET @migration_sql := IF(@column_exists = 0,
  'ALTER TABLE access_log ADD COLUMN actor_type VARCHAR(32) NULL',
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;

SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'access_log' AND column_name = 'actor_id'
);
SET @migration_sql := IF(@column_exists = 0,
  'ALTER TABLE access_log ADD COLUMN actor_id VARCHAR(64) NULL',
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;

SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'access_log' AND column_name = 'actor_phone'
);
SET @migration_sql := IF(@column_exists = 0,
  'ALTER TABLE access_log ADD COLUMN actor_phone VARCHAR(32) NULL',
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;

SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'sms_log' AND column_name = 'actor_type'
);
SET @migration_sql := IF(@column_exists = 0,
  'ALTER TABLE sms_log ADD COLUMN actor_type VARCHAR(32) NULL',
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;

SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'sms_log' AND column_name = 'actor_id'
);
SET @migration_sql := IF(@column_exists = 0,
  'ALTER TABLE sms_log ADD COLUMN actor_id VARCHAR(64) NULL',
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;

SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'sms_log' AND column_name = 'actor_phone'
);
SET @migration_sql := IF(@column_exists = 0,
  'ALTER TABLE sms_log ADD COLUMN actor_phone VARCHAR(32) NULL',
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;
