#!/usr/bin/env python3
"""Opt-in Ubuntu PAM integration; preview by default, --apply requires root."""
import argparse
import datetime
import difflib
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


def atomic_text(path, text):
    fd, temp = tempfile.mkstemp(prefix=path.name + '.', dir=path.parent)
    try:
        with os.fdopen(fd, 'w') as output:
            output.write(text)
        os.chmod(temp, 0o644)
        os.replace(temp, path)
    finally:
        if os.path.exists(temp):
            os.unlink(temp)


def pam_update(*options):
    subprocess.run(['/usr/sbin/pam-auth-update', '--package', *options],
                   env={**os.environ, 'DEBIAN_FRONTEND': 'noninteractive'}, check=True)


def restore(backup):
    root = system_path('var/backups/focaltech-pam').resolve()
    backup = backup.resolve()
    if backup.parent != root or not (backup / 'etc/pam.d/common-auth').is_file():
        raise ValueError('Invalid PAM backup directory')
    try:
        pam_update('--disable', 'fprintd-gnome', '--enable', 'fprintd')
    finally:
        for source in backup.rglob('*'):
            if source.is_file():
                relative = source.relative_to(backup)
                target = SYSTEM_ROOT / relative
                if relative.parts[:2] == ('etc', 'pam.d') or relative.parts[:3] == ('var', 'lib', 'pam'):
                    shutil.copy2(source, target)
        PROFILE.unlink(missing_ok=True)


def apply():
    old_common, old_gdm = COMMON.read_text(), GDM.read_text()
    expected = preview_common(old_common)
    new_gdm = configure_gdm(old_gdm)
    if PROFILE.exists():
        if (PROFILE.read_text() == PROFILE_TEXT and
                normalized(old_common) == normalized(expected) and old_gdm == new_gdm):
            print('GNOME fingerprint integration is already configured.')
            return
        raise ValueError('Custom profile already exists; review it before changing it')
    if not system_path('usr/share/pam-configs/fprintd').is_file():
        raise ValueError('The original fprintd PAM profile is missing')
    root = system_path('var/backups/focaltech-pam')
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    backup = root / (datetime.datetime.now().strftime('%Y%m%d-%H%M%S') + f'-{os.getpid()}')
    backup.mkdir(mode=0o700)
    sources = list(system_path('etc/pam.d').glob('common-*')) + [GDM]
    unchanged = {path: path.read_bytes() for path in sources
                 if path not in (COMMON, GDM) and path.is_file()}
    sources += [system_path('var/lib/pam') / name for name in
                ('auth', 'account', 'password', 'session', 'session-noninteractive', 'seen')]
    for source in sources:
        if source.is_file():
            target = backup / source.relative_to(SYSTEM_ROOT)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, target)
    print(f'Backup: {backup}', flush=True)
    print(f'Rollback: sudo python3 {Path(__file__).resolve()} --rollback {backup}', flush=True)
    try:
        atomic_text(PROFILE, PROFILE_TEXT)
        pam_update('--disable', 'fprintd', '--enable', 'fprintd-gnome')
        if normalized(COMMON.read_text()) != normalized(expected):
            raise ValueError('Generated common-auth differs from the tested stack')
        for path, content in unchanged.items():
            if path.read_bytes() != content:
                raise ValueError(f'Unrelated PAM stack changed: {path}')
        atomic_text(GDM, new_gdm)
    except BaseException:
        restore(backup)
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
    for path, before, after in [
        (COMMON, COMMON.read_text(), preview_common(COMMON.read_text())),
        (GDM, GDM.read_text(), configure_gdm(GDM.read_text()))]:
        print(''.join(difflib.unified_diff(before.splitlines(True), after.splitlines(True),
                                         fromfile=str(path), tofile=str(path))), end='')
    print('\nNew pam-auth-update profile:\n' + PROFILE_TEXT)


if __name__ == '__main__':
    main()
