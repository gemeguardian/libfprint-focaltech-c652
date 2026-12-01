# Optional Ubuntu GNOME integration

These helpers are opt-in and are not run by installing the driver. They target
Ubuntu systems using systemd, udev and `pam-auth-update`; they are not generic
PAM configuration tools. Keep the current session open while checking password
login and fingerprint authentication after a PAM change.

## Separate GNOME fingerprint service and retries

GNOME uses separate `gdm-password` and `gdm-fingerprint` PAM services. If both
request the same fingerprint reader, one can fail to claim it. A one-attempt
`pam_fprintd` configuration also ends authentication after the first non-match.

Preview the proposed change without privileges:

```sh
python3 scripts/configure-gnome-fingerprint.py
```

Apply the reviewed preview:

```sh
sudo python3 scripts/configure-gnome-fingerprint.py --apply
```

The helper creates a managed profile which skips fingerprint scanning for
`gdm-password` while preserving its password modules. Other services using
`common-auth` get three fingerprint attempts and a 10-second timeout. The
separate `gdm-fingerprint` service gets three attempts and a 30-second timeout.
It does not change the matching threshold or enrollment. No display-manager
restart is required.

PAM files and generator state are backed up under `/var/backups/focaltech-pam/`.
The helper verifies the generated authentication stack against its preview and
restores the backup if generation differs. It refuses an unsupported stack
instead of guessing. It prints the exact rollback command after installation:

```sh
sudo python3 scripts/configure-gnome-fingerprint.py --rollback BACKUP_DIRECTORY
```

## Reader-specific runtime power workaround

Some installations enable autosuspend for 2808:c652 through packaged hwdb
entries. One reader exhibited failed USB opens and re-enumeration after runtime
suspend. Preventing runtime autosuspend for this VID/PID allowed repeated opens;
this does not establish a universal firmware defect or fix system suspend.

```sh
sudo bash scripts/configure-reader-power.sh --apply
```

The helper requires the original runtime policy to be `auto`, refuses unrelated
or symlinked local rules, installs only the 2808:c652 override and checks the
reader's resulting `on/active` state. It re-finds the reader if waking it causes
re-enumeration and restores the previous fprintd service state. The global USB
policy, autosuspend delay and USB persist setting are unchanged. Keeping the
reader active may increase idle power consumption.

Rollback removes the exact managed rule and restores runtime policy `auto`:

```sh
sudo bash scripts/configure-reader-power.sh --rollback
```

Rollback also works when the reader is absent. If applying the rule fails after
installation, the printed rollback command remains available; the power helper
does not promise a transactional rollback of every udev or hardware failure.

## Validation

The Meson tests exercise actual libpam routing with temporary mock modules,
backup/rollback transactions and the real Ubuntu profile generator using
private PAM and debconf directories. They do not modify system authentication.
The libpam test needs audit calls permitted by the execution environment.

The routing tests check password success/failure, fingerprint fallback, GNOME
service isolation and Unix/SSS routing. On the development machine an explicit
wrong-finger rejection followed by successful right-finger authentication was
also observed. This does not certify other distributions or desktop versions.

A fourth suite checks the power helper against a private temporary sysfs/udev
tree with fake identity and service commands. It covers apply, idempotence,
rollback with/without a reader, foreign rules/symlinks, non-auto initial policy,
unrelated devices and service-state restoration, including a udev failure.
No real system configuration is changed by this test.
