# SPDX-License-Identifier: LGPL-2.1-or-later
"""Test PAM integration transactions on a temporary filesystem, without root."""
import contextlib
import importlib.util
import io
from pathlib import Path
import stat
import subprocess
import tempfile
import unittest
from unittest import mock


SCRIPT = Path(__file__).resolve().parents[1] / 'scripts/configure-gnome-fingerprint.py'
SPEC = importlib.util.spec_from_file_location('gnome_fingerprint_config', SCRIPT)
config = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(config)

ORIGINAL_AUTH = '''# managed authentication
auth [success=3 default=ignore] pam_fprintd.so max-tries=1 timeout=10 # debug
auth [success=2 default=ignore] pam_unix.so nullok try_first_pass
auth [success=1 default=ignore] pam_sss.so use_first_pass
auth requisite pam_deny.so
auth required pam_permit.so
auth optional pam_cap.so
'''
GENERATED_AUTH = '''# managed authentication
auth [success=1 default=ignore] pam_succeed_if.so service = gdm-password quiet
auth [success=3 default=ignore] pam_fprintd.so max-tries=3 timeout=10
auth [success=2 default=ignore] pam_unix.so nullok try_first_pass
auth [success=1 default=ignore] pam_sss.so use_first_pass
auth requisite pam_deny.so
auth required pam_permit.so
auth optional pam_cap.so
'''
ORIGINAL_GDM = 'auth required pam_fprintd.so\n@include common-account\n'


class PamTransactionTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='focaltech-pam-test-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.common = self.root / 'etc/pam.d/common-auth'
        self.gdm = self.root / 'etc/pam.d/gdm-fingerprint'
        self.profile = self.root / 'usr/share/pam-configs/fprintd-gnome'
        patcher = mock.patch.multiple(config, SYSTEM_ROOT=self.root,
                                     COMMON=self.common, GDM=self.gdm,
                                     PROFILE=self.profile)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.write('etc/pam.d/common-auth', ORIGINAL_AUTH)
        self.write('etc/pam.d/gdm-fingerprint', ORIGINAL_GDM)
        self.write('usr/share/pam-configs/fprintd', 'original package profile\n')
        for name in ('account', 'password', 'session', 'session-noninteractive'):
            self.write(f'etc/pam.d/common-{name}', f'# {name} unchanged\n')
        for name in ('auth', 'account', 'password', 'session', 'session-noninteractive', 'seen'):
            self.write(f'var/lib/pam/{name}', f'original {name} state\n')
        self.original = self.snapshot()
        self.output = io.StringIO()
        output_patch = contextlib.redirect_stdout(self.output)
        output_patch.__enter__()
        self.addCleanup(output_patch.__exit__, None, None, None)

    def write(self, relative, text):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def snapshot(self):
        return {path.relative_to(self.root): path.read_bytes()
                for subtree in ('etc/pam.d', 'var/lib/pam', 'usr/share/pam-configs')
                for path in (self.root / subtree).rglob('*') if path.is_file()}

    def backup(self):
        backups = list((self.root / 'var/backups/focaltech-pam').iterdir())
        self.assertEqual(len(backups), 1)
        return backups[0]

    def generate(self, *options):
        self.assertEqual(options, ('--disable', 'fprintd', '--enable', 'fprintd-gnome'))
        self.assertIn('Rollback:', self.output.getvalue())
        self.assertEqual(self.profile.read_text(), config.PROFILE_TEXT)
        self.common.write_text(GENERATED_AUTH)
        self.write('var/lib/pam/auth', 'generated auth state\n')
        self.write('var/lib/pam/seen', 'fprintd-gnome\n')

    def rollback_generator(self, *options):
        self.assertEqual(options, ('--disable', 'fprintd-gnome', '--enable', 'fprintd'))
        # Restoration must use backups, even if the generator rewrites files first.
        for relative in self.original:
            if relative.parts[0] in ('etc', 'var'):
                (self.root / relative).write_text('rollback generator output\n')

    def test_success_is_idempotent_and_restore_is_exact(self):
        with mock.patch.object(config, 'pam_update', side_effect=self.generate) as updater:
            config.apply()
            first = self.snapshot()
            config.apply()
            self.assertEqual(self.snapshot(), first)
            updater.assert_called_once()
        self.assertEqual(self.common.read_text(), GENERATED_AUTH)
        self.assertEqual(self.gdm.read_text(),
                         'auth required pam_fprintd.so max-tries=3 timeout=30\n@include common-account\n')
        self.assertEqual(stat.S_IMODE(self.profile.stat().st_mode), 0o644)
        backup = self.backup()
        self.assertEqual(stat.S_IMODE(backup.stat().st_mode), 0o700)
        self.assertEqual((backup / 'var/lib/pam/seen').read_bytes(),
                         self.original[Path('var/lib/pam/seen')])
        with mock.patch.object(config, 'pam_update', side_effect=self.rollback_generator):
            config.restore(backup)
        self.assertEqual(self.snapshot(), self.original)

    def test_wrong_generated_auth_rolls_back_every_file(self):
        def update(*options):
            if options[1] == 'fprintd':
                self.generate(*options)
                self.common.write_text('auth sufficient pam_permit.so\n')
            else:
                self.rollback_generator(*options)
        with mock.patch.object(config, 'pam_update', side_effect=update) as updater:
            with self.assertRaisesRegex(ValueError, 'Generated common-auth'):
                config.apply()
            self.assertEqual(updater.call_count, 2)
        self.assertEqual(self.snapshot(), self.original)

    def test_unrelated_stack_change_rolls_back(self):
        def update(*options):
            if options[1] == 'fprintd':
                self.generate(*options)
                self.write('etc/pam.d/common-account', '# unexpected change\n')
            else:
                self.rollback_generator(*options)
        with mock.patch.object(config, 'pam_update', side_effect=update):
            with self.assertRaisesRegex(ValueError, 'Unrelated PAM stack changed'):
                config.apply()
        self.assertEqual(self.snapshot(), self.original)

    def test_generator_failure_rolls_back(self):
        def update(*options):
            if options[1] == 'fprintd':
                self.generate(*options)
                raise subprocess.CalledProcessError(1, 'simulated pam-auth-update')
            self.rollback_generator(*options)
        with mock.patch.object(config, 'pam_update', side_effect=update):
            with self.assertRaises(subprocess.CalledProcessError):
                config.apply()
        self.assertEqual(self.snapshot(), self.original)

    def test_restore_files_even_when_rollback_generator_fails(self):
        with mock.patch.object(config, 'pam_update', side_effect=self.generate):
            config.apply()
        with mock.patch.object(config, 'pam_update', side_effect=RuntimeError('generator failed')):
            with self.assertRaisesRegex(RuntimeError, 'generator failed'):
                config.restore(self.backup())
        self.assertEqual(self.snapshot(), self.original)

    def test_rollback_refuses_later_changes_before_any_write(self):
        for relative in ('etc/pam.d/common-auth', 'etc/pam.d/common-account',
                         'var/lib/pam/seen', 'usr/share/pam-configs/fprintd-gnome',
                         'etc/pam.d/common-new'):
            with self.subTest(relative=relative):
                with mock.patch.object(config, 'pam_update', side_effect=self.generate):
                    config.apply()
                backup = self.backup()
                path = self.root / relative
                original = path.read_bytes() if path.exists() else None
                path.write_text('later package or administrator change\n')
                changed = self.snapshot()
                with mock.patch.object(config, 'pam_update') as updater:
                    with self.assertRaisesRegex(ValueError, 'changed after apply'):
                        config.restore(backup)
                    updater.assert_not_called()
                self.assertEqual(self.snapshot(), changed)
                if original is None:
                    path.unlink()
                else:
                    path.write_bytes(original)
                with mock.patch.object(config, 'pam_update', side_effect=self.rollback_generator):
                    config.restore(backup)
                import shutil
                shutil.rmtree(backup)

    def test_reapply_after_gdm_upgrade_only_edits_gdm(self):
        with mock.patch.object(config, 'pam_update', side_effect=self.generate):
            config.apply()
        first_backup = self.backup()
        self.gdm.write_text('# upgraded gdm configuration\n' + ORIGINAL_GDM)
        before = self.snapshot()
        with mock.patch.object(config, 'pam_update') as updater:
            config.apply()
            updater.assert_not_called()
        after = self.snapshot()
        self.assertEqual({k: v for k, v in before.items() if k != Path('etc/pam.d/gdm-fingerprint')},
                         {k: v for k, v in after.items() if k != Path('etc/pam.d/gdm-fingerprint')})
        backup = next(p for p in first_backup.parent.iterdir() if p != first_backup)
        with mock.patch.object(config, 'pam_update') as updater:
            config.restore(backup)
            updater.assert_not_called()
        self.assertEqual(self.snapshot(), before)

    def test_missing_gdm_has_clear_error_without_mutation(self):
        self.gdm.unlink()
        before = self.snapshot()
        with mock.patch.object(config, 'pam_update') as updater:
            with self.assertRaisesRegex(ValueError, 'GNOME fingerprint service is missing'):
                config.apply()
            updater.assert_not_called()
        self.assertEqual(self.snapshot(), before)

    def test_failed_atomic_write_leaves_live_file_unchanged(self):
        with mock.patch.object(config.os, 'fsync', side_effect=OSError('disk full')):
            with self.assertRaisesRegex(OSError, 'disk full'):
                config.atomic_text(self.common, 'replacement')
        self.assertEqual(self.snapshot(), self.original)
        self.assertEqual(list(self.common.parent.glob('common-auth.*')), [])

    def test_corrupt_backup_refused_before_any_mutation(self):
        with mock.patch.object(config, 'pam_update', side_effect=self.generate):
            config.apply()
        before = self.snapshot()
        backup = self.backup()
        (backup / 'etc/pam.d/common-auth').write_text('damaged backup')
        with mock.patch.object(config, 'pam_update') as updater:
            with self.assertRaisesRegex(ValueError, 'backup is damaged'):
                config.restore(backup)
            updater.assert_not_called()
        self.assertEqual(self.snapshot(), before)

    def test_atomic_restore_preserves_original_permissions(self):
        self.common.chmod(0o640)
        with mock.patch.object(config, 'pam_update', side_effect=self.generate):
            config.apply()
        self.common.chmod(0o644)
        with mock.patch.object(config, 'pam_update', side_effect=self.rollback_generator):
            config.restore(self.backup())
        self.assertEqual(stat.S_IMODE(self.common.stat().st_mode), 0o640)

    def test_invalid_backup_does_not_call_generator(self):
        outside = self.root / 'untrusted-backup'
        (outside / 'etc/pam.d').mkdir(parents=True)
        (outside / 'etc/pam.d/common-auth').write_text(ORIGINAL_AUTH)
        with mock.patch.object(config, 'pam_update') as updater:
            with self.assertRaisesRegex(ValueError, 'Invalid PAM backup'):
                config.restore(outside)
            updater.assert_not_called()
        self.assertEqual(self.snapshot(), self.original)


if __name__ == '__main__':
    unittest.main()
