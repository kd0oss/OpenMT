-- For an OpenMT database that is already there (a new one gets this from db/openmt.sql):
--   mysql -u root -p modem_host < cross.sql
-- Adds the service to the Services tab, and an index so that a callsign is found at once in the DMR id list.
INSERT IGNORE INTO services (unit, label, description, sort_order) VALUES
  ('cross-gateway.service', 'Cross gateway', 'DMR radio on YSF and NXDN reflectors', 32);
ALTER TABLE dmr_ids ADD INDEX IF NOT EXISTS idx_callsign (Callsign);
