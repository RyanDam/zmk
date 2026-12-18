# Backlogs — moved

The backlog for this workspace (this `zmk/` repo, `../zmk-config/`, and the
workspace tooling) now lives at the **workspace root**: [`../../backlogs/`](../../backlogs/).

This merge happened because product work routinely spans both repos and the old
repo-local backlog couldn't cover `zmk-config/` or the tooling. All ESP-port
items and their history were moved unchanged; the ESP-port phase plan and
investigation report were removed in the 2026-12 cleanup — git history keeps
them.

Use the helper script from the workspace root:

```sh
python3 ../.agents/skills/backlog-manager/scripts/backlog.py list --backlogs ../backlogs --open
```

Do not add new items here.
