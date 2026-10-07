-- Ensure existing device_commands tables accept the timeout state.
-- Older ENUM definitions may have stored unsupported values as the empty
-- ENUM value; preserve those records as failed before expanding the ENUM.
UPDATE device_commands SET status = 'failed' WHERE status = '';

ALTER TABLE device_commands
  MODIFY status ENUM('pending','confirmed','rejected','failed','timed_out')
  NOT NULL DEFAULT 'pending';