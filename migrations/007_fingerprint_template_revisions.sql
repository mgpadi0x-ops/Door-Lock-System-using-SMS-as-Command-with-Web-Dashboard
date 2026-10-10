SET @column_exists := (
  SELECT COUNT(*) FROM information_schema.columns
  WHERE table_schema = DATABASE() AND table_name = 'fingerprint_templates' AND column_name = 'template_revision'
);
SET @migration_sql := IF(@column_exists = 0,
  "ALTER TABLE fingerprint_templates ADD COLUMN template_revision CHAR(64) NOT NULL DEFAULT '' AFTER template_sha256",
  'SELECT 1'
);
PREPARE migration_stmt FROM @migration_sql;
EXECUTE migration_stmt;
DEALLOCATE PREPARE migration_stmt;