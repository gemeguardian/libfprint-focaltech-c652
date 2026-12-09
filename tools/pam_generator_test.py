#!/usr/bin/env python3
"""Exercise Ubuntu's PAM generator with private PAM and debconf directories."""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


SCRIPT = Path(__file__).resolve().parents[1] / 'scripts/configure-gnome-fingerprint.py'
spec = importlib.util.spec_from_file_location('gnome_fingerprint', SCRIPT)
config = importlib.util.module_from_spec(spec)
spec.loader.exec_module(config)

UNIX = '''Name: Test Unix authentication
Default: yes
Priority: 256
Auth-Type: Primary
Auth:
 [success=end default=ignore] pam_unix.so nullok try_first_pass
Auth-Initial:
 [success=end default=ignore] pam_unix.so nullok
Account-Type: Primary
Account:
 [success=end new_authtok_reqd=done default=ignore] pam_unix.so
Session-Type: Additional
Session:
 required pam_unix.so
Password-Type: Primary
Password:
 [success=end default=ignore] pam_unix.so yescrypt
'''
FPRINT = '''Name: Test fingerprint authentication
Default: no
Priority: 260
Conflicts: fprint
Auth-Type: Primary
Auth:
 [success=end default=ignore] pam_fprintd.so max-tries=1 timeout=10 # debug
'''


def main():
    generator = shutil.which('pam-auth-update')
    templates = Path('/var/lib/dpkg/info/libpam-runtime.templates')
    if not generator or not templates.is_file():
        print('SKIP: Ubuntu pam-auth-update and its debconf templates are unavailable')
        return 77
    with tempfile.TemporaryDirectory(prefix='focaltech-pam-generator-') as directory:
        root = Path(directory)
        profiles = root / 'usr/share/pam-configs'
        pam = root / 'etc/pam.d'
        for path in (profiles, pam, root / 'var/lib/pam'):
            path.mkdir(parents=True)
        (profiles / 'unix').write_text(UNIX)
        (profiles / 'fprintd').write_text(FPRINT)
        # --root affects PAM paths only. Replace debconf's system configuration
        # as well, so template registration and selections cannot touch host DBs.
        rc = root / 'debconf.conf'
        rc.write_text(f'''Config: testconfig
Templates: testtemplates

Name: testconfig
Driver: File
Filename: {root / 'config.dat'}

Name: testtemplates
Driver: File
Filename: {root / 'templates.dat'}
''')
        env = {key: value for key, value in os.environ.items()
               if not key.startswith('DEBCONF_') and key != 'DEBIAN_HAS_FRONTEND'}
        env.pop('DPKG_ROOT', None)
        env.update(DEBCONF_SYSTEMRC=str(rc), DEBCONF_NOWARNINGS='yes',
                   DEBIAN_FRONTEND='noninteractive')

        def generate(*options):
            subprocess.run([generator, '--root', str(root), '--package', *options],
                           env=env, check=True, capture_output=True, text=True,
                           timeout=20)

        # Force is confined to the newly created empty fixture root.
        try:
            generate('--force', '--enable', 'unix', 'fprintd')
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired, OSError) as error:
            print(f'SKIP: isolated pam-auth-update --root cannot run: {error}')
            return 77
        before = (pam / 'common-auth').read_text()
        expected = config.preview_common(before)
        other = {path: path.read_bytes() for path in pam.glob('common-*')
                 if path.name != 'common-auth'}
        assert other, 'Fixture did not generate the unrelated PAM stacks'
        (profiles / 'fprintd-gnome').write_text(config.PROFILE_TEXT)
        generate('--disable', 'fprintd', '--enable', 'fprintd-gnome')
        actual = (pam / 'common-auth').read_text()
        assert config.normalized(actual) == config.normalized(expected), (
            'Generated common-auth differs from preview', expected, actual)
        assert all(path.read_bytes() == content for path, content in other.items()), (
            'Fingerprint profile unexpectedly changed another PAM stack')
        generate('--disable', 'fprintd', '--enable', 'fprintd-gnome')
        assert (pam / 'common-auth').read_text() == actual, 'Generator is not idempotent'
        generate('--disable', 'fprintd-gnome', '--enable', 'fprintd')
        assert config.normalized((pam / 'common-auth').read_text()) == config.normalized(before), (
            'Re-enabling the original profile did not restore common-auth')
        print('PASS: isolated pam-auth-update generation, other stacks, idempotence, rollback')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
