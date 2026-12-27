Configuration backup and restore
--------------------------------
Dashboard: Settings tab -> Manage Data -> "Configuration backup".
  Download   saves openmt-config-YYYYMMDD-HHMM.json (all rows of the config table plus the saved Firmware tab sets).
  Restore    choose the file; a preview shows what would be added/changed; "Restore" writes it.

Command line (on the Pi, same file format):
  php openmt_config.php export  backup.json
  php openmt_config.php check   backup.json     (preview only)
  php openmt_config.php restore backup.json

Notes: the file contains passwords that are settings (e.g. BrandMeister) - keep it private. It does not contain the
dashboard login, call history or lists. A restore never deletes settings. Restart the services afterwards.
