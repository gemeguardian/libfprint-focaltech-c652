#!/usr/bin/env python3
"""Opt-in Ubuntu PAM integration; preview by default, --apply requires root."""
import argparse
import datetime
import difflib
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

SYSTEM_ROOT = Path('/')


def system_path(relative):
    return SYSTEM_ROOT / relative


PROFILE = system_path('usr/share/pam-configs/fprintd-gnome')
COMMON = system_path('etc/pam.d/common-auth')
GDM = system_path('etc/pam.d/gdm-fingerprint')
GUARD = '[success=1 default=ignore] pam_succeed_if.so service = gdm-password quiet'
MODULE = 'pam_fprintd.so max-tries=3 timeout=10'
PROFILE_TEXT = f'''Name: Fingerprint authentication with separate GNOME service
Default: no
Priority: 260
Conflicts: fprint fprintd
Auth-Type: Primary
Auth:
\t{GUARD}
\t[success=end default=ignore] {MODULE}
'''


def normalized(text):
    return [' '.join(line.split()) for line in text.splitlines() if line.strip()]


def preview_common(text):
    lines = text.splitlines(keepends=True)
    matches = [i for i, line in enumerate(lines)
               if re.match(r'^auth\s', line) and 'pam_fprintd.so' in line]
    if len(matches) != 1:
        raise ValueError('Expected exactly one fingerprint auth line in common-auth')
    i = matches[0]
    if i > 0 and ' '.join(lines[i-1].split()) == 'auth ' + GUARD:
        del lines[i-1]
        i -= 1
    old = lines[i]
    if not re.search(r'\[success=\d+ default=ignore\]', old):
        raise ValueError('Unexpected fingerprint control flags; refusing to guess')
    prefix = old.split('pam_fprintd.so', 1)[0]
    lines[i:i+1] = ['auth\t' + GUARD + '\n', prefix + MODULE + '\n']
    return ''.join(lines)


def configure_gdm(text):
    result, count = re.subn(r'^(auth\s+required\s+)pam_fprintd\.so[^\n]*$',
                           r'\1pam_fprintd.so max-tries=3 timeout=30', text, flags=re.M)
    if count != 1:
        raise ValueError('Expected exactly one required fingerprint auth line in gdm-fingerprint')
    return result


def atomic_bytes(path, content, metadata=None):
    fd, temp = tempfile.mkstemp(prefix=path.name + '.', dir=path.parent)
    try:
        with os.fdopen(fd, 'wb') as output:
            output.write(content)
            if metadata is not None:
                info = metadata.stat()
                if os.geteuid() == 0:
                    os.fchown(output.fileno(), info.st_uid, info.st_gid)
                os.fchmod(output.fileno(), info.st_mode & 0o7777)
            else:
                os.fchmod(output.fileno(), 0o644)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temp, path)
        directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    finally:
        if os.path.exists(temp):
            os.unlink(temp)


def atomic_text(path, text):
    atomic_bytes(path, text.encode())


def pam_update(*options):
    subprocess.run(['/usr/sbin/pam-auth-update', '--package', *options],
                   env={**os.environ, 'DEBIAN_FRONTEND': 'noninteractive'}, check=True)


def tracked_paths():
    return sorted(set([PROFILE, GDM, COMMON] +
                      list(system_path('etc/pam.d').glob('common-*')) +
                      [system_path('var/lib/pam') / name for name in
                       ('auth', 'account', 'password', 'session', 'session-noninteractive', 'seen')]))


def snapshot():
    return {str(path.relative_to(SYSTEM_ROOT)):
            hashlib.sha256(path.read_bytes()).hexdigest() if path.exists() else None
            for path in tracked_paths()}


def restore(backup, *, failed_apply=False):
    root = system_path('var/backups/focaltech-pam').resolve()
    backup = backup.resolve()
    manifest_path = backup / 'before.json'
    if backup.parent != root or not manifest_path.is_file():
        raise ValueError('Invalid PAM backup directory (a transaction manifest is required)')
    before = json.loads(manifest_path.read_text())
    allowed = set(snapshot())
    if not set(before).issubset(allowed) or 'etc/pam.d/common-auth' not in before:
        raise ValueError('Invalid PAM backup manifest')
    # Check every live file before running the generator or restoring anything.
    if not failed_apply:
        post = backup / 'after.json'
        if not post.is_file() or snapshot() != json.loads(post.read_text()):
            raise ValueError('PAM configuration changed after apply; rollback refused. '
                             'Review the backup and current configuration manually.')
    for relative, digest in before.items():
        if digest is not None:
            source = backup / relative
            if hashlib.sha256(source.read_bytes()).hexdigest() != digest:
                raise ValueError(f'PAM backup is damaged: {source}')
    original_profile = before[str(PROFILE.relative_to(SYSTEM_ROOT))]
    try:
        if original_profile is None and PROFILE.exists():
            pam_update('--disable', 'fprintd-gnome', '--enable', 'fprintd')
    finally:
        # Same-directory rename prevents a failed write from truncating live PAM.
        for relative, digest in before.items():
            target = SYSTEM_ROOT / relative
            if digest is None:
                target.unlink(missing_ok=True)
            else:
                source = backup / relative
                if hashlib.sha256(source.read_bytes()).hexdigest() != digest:
                    raise ValueError(f'PAM backup is damaged: {source}')
                atomic_bytes(target, source.read_bytes(), metadata=source)


def read_configuration():
    if not GDM.is_file():
        raise ValueError('GNOME fingerprint service is missing: '
                         f'{GDM}. Install/configure GDM before using this helper.')
    return COMMON.read_text(), GDM.read_text()


def apply():
    old_common, old_gdm = read_configuration()
    expected = preview_common(old_common)
    new_gdm = configure_gdm(old_gdm)
    existing = PROFILE.exists()
    if existing:
        if PROFILE.read_text() != PROFILE_TEXT:
            raise ValueError('Custom profile already exists; review it before changing it')
        if normalized(old_common) != normalized(expected):
            raise ValueError('Managed profile exists but common-auth has changed; review it first')
        if old_gdm == new_gdm:
            print('GNOME fingerprint integration is already configured.')
            return
    if not system_path('usr/share/pam-configs/fprintd').is_file():
        raise ValueError('The original fprintd PAM profile is missing')
    root = system_path('var/backups/focaltech-pam')
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    backup = Path(tempfile.mkdtemp(prefix=datetime.datetime.now().strftime('%Y%m%d-%H%M%S-'),
                                   dir=root))
    before = snapshot()
    unchanged = {path: path.read_bytes() for path in tracked_paths()
                 if path not in (COMMON, GDM, PROFILE) and path.is_file()}
    for relative, digest in before.items():
        if digest is not None:
            source = SYSTEM_ROOT / relative
            target = backup / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, target)
    atomic_text(backup / 'before.json', json.dumps(before, sort_keys=True))
    print(f'Backup: {backup}', flush=True)
    print(f'Rollback: sudo python3 {Path(__file__).resolve()} --rollback {backup}', flush=True)
    try:
        if not existing:
            atomic_text(PROFILE, PROFILE_TEXT)
            pam_update('--disable', 'fprintd', '--enable', 'fprintd-gnome')
        if normalized(COMMON.read_text()) != normalized(expected):
            raise ValueError('Generated common-auth differs from the tested stack')
        for path, content in unchanged.items():
            # Generator state is expected to change when enabling the profile.
            if path.parent == COMMON.parent and path.read_bytes() != content:
                raise ValueError(f'Unrelated PAM stack changed: {path}')
        atomic_text(GDM, new_gdm)
        atomic_text(backup / 'after.json', json.dumps(snapshot(), sort_keys=True))
    except BaseException:
        restore(backup, failed_apply=True)
        raise
    print('GNOME fingerprint: 3 attempts; gdm-password skips fingerprint scanning.')
    print('Password modules and the match threshold are unchanged.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--apply', action='store_true')
    group.add_argument('--rollback', type=Path)
    args = parser.parse_args()
    if args.apply or args.rollback:
        if os.geteuid() != 0:
            parser.error('Run this operation with sudo from an ordinary terminal')
        if args.rollback:
            restore(args.rollback)
            print('Previous PAM configuration restored.')
        else:
            apply()
        return
    old_common, old_gdm = read_configuration()
    for path, before, after in [
        (COMMON, old_common, preview_common(old_common)),
        (GDM, old_gdm, configure_gdm(old_gdm))]:
        print(''.join(difflib.unified_diff(before.splitlines(True), after.splitlines(True),
                                         fromfile=str(path), tofile=str(path))), end='')
    print('\nNew pam-auth-update profile:\n' + PROFILE_TEXT)


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(f'Error: {error}') from None
