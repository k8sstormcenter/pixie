ALTER TABLE users
  ADD COLUMN data_access_role VARCHAR(32) NOT NULL DEFAULT 'every_day_debug'
  CONSTRAINT users_data_access_role_check CHECK (data_access_role IN ('every_day_debug', 'sensitive_data_access'));

ALTER TABLE users
  ADD COLUMN is_org_admin BOOLEAN NOT NULL DEFAULT FALSE;

UPDATE users u
SET is_org_admin = TRUE
FROM (
  SELECT DISTINCT ON (org_id) id
  FROM users
  WHERE org_id IS NOT NULL AND is_approved = TRUE
  ORDER BY org_id, created_at ASC
) founder
WHERE u.id = founder.id;

ALTER TABLE orgs
  ADD COLUMN p2_scrubbing_enabled BOOLEAN NOT NULL DEFAULT FALSE;

CREATE TABLE user_role_audit_log (
  id UUID UNIQUE NOT NULL DEFAULT uuid_generate_v4(),
  org_id UUID NOT NULL REFERENCES orgs(id) ON DELETE CASCADE,
  actor_user_id UUID,
  target_user_id UUID,
  action VARCHAR(64) NOT NULL,
  old_value VARCHAR(64) NOT NULL,
  new_value VARCHAR(64) NOT NULL,
  created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (id)
);

CREATE INDEX idx_user_role_audit_log_org_id ON user_role_audit_log (org_id);
