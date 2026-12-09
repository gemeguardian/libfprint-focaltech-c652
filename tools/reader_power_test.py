#!/usr/bin/env python3
"""Exercise reader power setup using temporary files and fake system services."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[1]


class ReaderPowerTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='focaltech-power-test-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        for directory in ('scripts', 'config', 'rules', 'devices', 'bin'):
            (self.root / directory).mkdir()
        self.rule = self.root / 'rules/99-focaltech-c652-power.rules'
        self.source = self.root / 'config/99-focaltech-c652-power.rules'
        shutil.copyfile(REPO / 'config/99-focaltech-c652-power.rules', self.source)
        script = (REPO / 'scripts/configure-reader-power.sh').read_text()
        replacements = {
            '/etc/udev/rules.d/99-focaltech-c652-power.rules': str(self.rule),
            '/var/lib/focaltech-c652-power': str(self.root / 'saved-state'),
            '/sys/bus/usb/devices/': str(self.root / 'devices') + '/',
        }
        for original, replacement in replacements.items():
            self.assertEqual(script.count(original), 1, 'update isolation for changed script')
            script = script.replace(original, replacement)
        self.assertNotIn('/etc/udev/', script)
        self.assertNotIn('/sys/bus/usb/', script)
        self.script = self.root / 'scripts/configure-reader-power.sh'
        self.script.write_text(script)
        self.state = self.root / 'service-state'
        self.state.write_text('inactive')
        self.log = self.root / 'calls.jsonl'
        mock = self.root / 'bin/mock'
        mock.write_text('''#!/usr/bin/env python3
import json, os, pathlib, sys
root = pathlib.Path(os.environ['READER_POWER_TEST_ROOT'])
name, args = pathlib.Path(sys.argv[0]).name, sys.argv[1:]
with (root / 'calls.jsonl').open('a') as log:
    log.write(json.dumps([name, *args]) + '\\n')
if name == 'id':
    assert args == ['-u']
    print('0')
elif name == 'systemctl':
    state = root / 'service-state'
    assert args[-1] == 'fprintd.service'
    if args[0] == 'is-active':
        sys.exit(0 if state.read_text() == 'active' else 3)
    assert args[0] in ('start', 'stop')
    state.write_text('active' if args[0] == 'start' else 'inactive')
elif name == 'udevadm':
    assert args[0] in ('control', 'trigger', 'settle')
    if os.environ.get('READER_POWER_TEST_UDEV_FAIL'):
        sys.exit(1)
else:
    sys.exit(99)
''')
        mock.chmod(0o700)
        for command in ('id', 'systemctl', 'udevadm'):
            (self.root / 'bin' / command).symlink_to(mock)
        self.env = dict(os.environ, PATH=f'{self.root / "bin"}:/usr/bin:/bin',
                        READER_POWER_TEST_ROOT=str(self.root))
        self.env.pop('READER_POWER_TEST_UDEV_FAIL', None)

    def device(self, name='1-1', vendor='2808', product='c652', policy='auto'):
        node = self.root / 'devices' / name
        (node / 'power').mkdir(parents=True)
        for file, value in [('idVendor', vendor), ('idProduct', product),
                            ('power/control', policy), ('power/runtime_status', 'active')]:
            (node / file).write_text(value + '\n')
        return node

    def run_script(self, action, success=True):
        result = subprocess.run(['bash', str(self.script), action], env=self.env,
                                capture_output=True, text=True, timeout=15)
        self.assertEqual(result.returncode == 0, success,
                         f'exit {result.returncode}: {result.stdout}\n{result.stderr}')

    def calls(self):
        return [json.loads(line) for line in self.log.read_text().splitlines()]

    def assert_no_mutations(self):
        self.assertEqual(self.calls(), [['id', '-u']])
        self.assertEqual(self.state.read_text(), 'inactive')

    def test_apply_idempotent_rollback_and_active_service(self):
        reader = self.device()
        other = self.device('2-1', vendor='9999')
        self.state.write_text('active')
        for action, policy in [('--apply', 'on'), ('--apply', 'on'), ('--rollback', 'auto')]:
            with self.subTest(action=action):
                self.run_script(action)
                self.assertEqual((reader / 'power/control').read_text().strip(), policy)
                self.assertEqual((other / 'power/control').read_text().strip(), 'auto')
                self.assertEqual(self.state.read_text(), 'active')
                if action == '--apply':
                    self.assertEqual(self.rule.read_bytes(), self.source.read_bytes())
                    self.assertEqual(self.rule.stat().st_mode & 0o777, 0o644)
                else:
                    self.assertFalse(self.rule.exists())
        actions = [call[1] for call in self.calls() if call[0] == 'systemctl']
        self.assertEqual(actions, ['is-active', 'stop', 'start'] * 2)

    def test_apply_and_rollback_preserve_inactive_service(self):
        self.device()
        self.run_script('--apply')
        self.run_script('--rollback')
        self.assertEqual(self.state.read_text(), 'inactive')
        actions = [call[1] for call in self.calls() if call[0] == 'systemctl']
        self.assertEqual(actions, ['is-active', 'stop', 'stop'] * 2)

    def test_absent_device_apply_rejected_and_rollback_removes_rule(self):
        self.run_script('--apply', success=False)
        self.assert_no_mutations()
        self.assertFalse(self.rule.exists())
        reader = self.device()
        self.run_script('--apply')
        shutil.rmtree(reader)
        self.state.write_text('active')
        self.run_script('--rollback', success=False)
        self.assertTrue((self.root / 'saved-state/original-policy').exists())
        reader = self.device()
        self.run_script('--rollback')
        self.assertFalse(self.rule.exists())
        self.assertEqual(self.state.read_text(), 'active')
        # A second rollback must neither start nor stop the daemon.
        before = len(self.calls())
        self.run_script('--rollback')
        self.assertEqual(self.calls()[before:], [['id', '-u']])

    def test_foreign_rule_and_symlink_rejected(self):
        reader = self.device()
        self.rule.write_text('foreign rule\n')
        for action in ('--apply', '--rollback'):
            self.run_script(action, success=False)
            self.assertEqual(self.rule.read_text(), 'foreign rule\n')
        self.rule.unlink()
        self.rule.symlink_to(self.source)
        self.run_script('--apply', success=False)
        self.assertTrue(self.rule.is_symlink())
        self.assertEqual((reader / 'power/control').read_text().strip(), 'auto')
        self.assertTrue(all(call == ['id', '-u'] for call in self.calls()))

    def test_original_on_policy_is_restored(self):
        reader = self.device(policy='on')
        self.run_script('--apply')
        self.run_script('--rollback')
        self.assertEqual((reader / 'power/control').read_text().strip(), 'on')

    def test_noop_apply_does_not_interrupt_prompt(self):
        self.device()
        self.run_script('--apply')
        before = len(self.calls())
        self.run_script('--apply')
        self.assertEqual(self.calls()[before:], [['id', '-u']])

    def test_mixed_original_policies_are_restored(self):
        first = self.device('1-1', policy='auto')
        second = self.device('1-2', policy='on')
        self.run_script('--apply')
        self.run_script('--rollback')
        self.assertEqual((first / 'power/control').read_text().strip(), 'auto')
        self.assertEqual((second / 'power/control').read_text().strip(), 'on')

    def test_missing_one_reader_keeps_original_state_for_retry(self):
        self.device('1-1')
        second = self.device('1-2', policy='on')
        self.run_script('--apply')
        shutil.rmtree(second)
        self.run_script('--rollback', success=False)
        self.assertTrue((self.root / 'saved-state/original-policy').exists())
        second = self.device('1-2', policy='auto')
        self.run_script('--rollback')
        self.assertEqual((second / 'power/control').read_text().strip(), 'on')
        self.assertFalse((self.root / 'saved-state/original-policy').exists())

    def test_legacy_rule_without_saved_state_is_not_guessed(self):
        reader = self.device(policy='on')
        shutil.copyfile(self.source, self.rule)
        self.run_script('--apply')
        self.run_script('--rollback', success=False)
        self.assertTrue(self.rule.exists())
        self.assertEqual((reader / 'power/control').read_text().strip(), 'on')
        self.assertTrue(all(call == ['id', '-u'] for call in self.calls()))

    def test_service_state_restored_after_udev_failure(self):
        self.device()
        self.env['READER_POWER_TEST_UDEV_FAIL'] = '1'
        for initial in ('active', 'inactive'):
            with self.subTest(initial=initial):
                self.state.write_text(initial)
                self.run_script('--apply', success=False)
                self.assertEqual(self.state.read_text(), initial)
                self.rule.unlink(missing_ok=True)
                (self.root / 'saved-state/original-policy').unlink(missing_ok=True)


if __name__ == '__main__':
    unittest.main(verbosity=2)
