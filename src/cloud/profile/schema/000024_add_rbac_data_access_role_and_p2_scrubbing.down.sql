DROP TABLE IF EXISTS user_role_audit_log;
ALTER TABLE orgs DROP COLUMN IF EXISTS p2_scrubbing_enabled;
ALTER TABLE users DROP COLUMN IF EXISTS is_org_admin;
ALTER TABLE users DROP COLUMN IF EXISTS data_access_role;
