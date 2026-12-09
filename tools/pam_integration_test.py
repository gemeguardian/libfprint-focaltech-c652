#!/usr/bin/env python3
"""Test GNOME PAM routing in temporary services, without changing system PAM."""
import ctypes
import ctypes.util
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / 'scripts/configure-gnome-fingerprint.py'
SPEC = importlib.util.spec_from_file_location('configure_gnome_fingerprint', SCRIPT)
CONFIG = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(CONFIG)

COMMON = '''# Managed authentication stack
auth [success=3 default=ignore] pam_fprintd.so max-tries=1 timeout=10 # debug
auth [success=2 default=ignore] pam_unix.so nullok try_first_pass
auth [success=1 default=ignore] pam_sss.so use_first_pass
auth requisite pam_deny.so
auth required pam_permit.so
auth optional pam_cap.so
'''
GDM = '''auth requisite pam_nologin.so
auth required pam_succeed_if.so user != root quiet_success
auth required pam_fprintd.so
auth optional pam_gnome_keyring.so
@include common-account
password required pam_fprintd.so
'''


class TransformTests(unittest.TestCase):
    def test_common_preserves_password_stack_and_is_idempotent(self):
        result = CONFIG.preview_common(COMMON)
        self.assertEqual(result, CONFIG.preview_common(result))
        self.assertEqual(result.splitlines()[3:], COMMON.splitlines()[2:])
        self.assertIn('auth\t' + CONFIG.GUARD + '\n', result)
        self.assertIn('[success=3 default=ignore] ' + CONFIG.MODULE, result)

    def test_gdm_changes_only_auth_module_and_is_idempotent(self):
        expected = GDM.replace('auth required pam_fprintd.so\n',
                               'auth required pam_fprintd.so max-tries=3 timeout=30\n')
        self.assertEqual(CONFIG.configure_gdm(GDM), expected)
        self.assertEqual(CONFIG.configure_gdm(expected), expected)

    def test_ambiguous_or_unexpected_configs_fail_closed(self):
        for text in ('', COMMON + COMMON, COMMON.replace('[success=3 default=ignore]', 'required')):
            with self.subTest(text=text), self.assertRaises(ValueError):
                CONFIG.preview_common(text)
        for text in ('', GDM + GDM, GDM.replace('auth required pam_fprintd', 'auth sufficient pam_fprintd')):
            with self.subTest(text=text), self.assertRaises(ValueError):
                CONFIG.configure_gdm(text)


class Conversation(ctypes.Structure):
    # All test modules are noninteractive. A prompt is an unexpected failure.
    CALLBACK = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int, ctypes.c_void_p,
                               ctypes.c_void_p, ctypes.c_void_p)
    _fields_ = [('conv', CALLBACK), ('appdata_ptr', ctypes.c_void_p)]


class PamRoutingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix='focaltech-pam-test-')
        cls.root = Path(cls.temporary.name)
        cls.addClassCleanup(cls.temporary.cleanup)
        library = ctypes.util.find_library('pam')
        if not library:
            raise unittest.SkipTest('libpam is unavailable')
        cls.pam = ctypes.CDLL(library)
        if not hasattr(cls.pam, 'pam_start_confdir'):
            raise unittest.SkipTest('libpam does not support isolated configuration directories')
        cls.pam.pam_start_confdir.argtypes = [ctypes.c_char_p, ctypes.c_char_p,
            ctypes.POINTER(Conversation), ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p)]
        cls.pam.pam_start_confdir.restype = ctypes.c_int
        cls.pam.pam_authenticate.argtypes = [ctypes.c_void_p, ctypes.c_int]
        cls.pam.pam_authenticate.restype = ctypes.c_int
        cls.pam.pam_end.argtypes = [ctypes.c_void_p, ctypes.c_int]
        cls.pam.pam_end.restype = ctypes.c_int
        cls.succeed_if = next((p for base in (Path('/usr/lib'), Path('/lib'))
            for p in base.glob('*/security/pam_succeed_if.so')), None)
        if cls.succeed_if is None:
            raise unittest.SkipTest('pam_succeed_if is unavailable')
        cc = shutil.which('cc')
        if not cc:
            raise unittest.SkipTest('C compiler is unavailable')
        source = cls.root / 'mock.c'
        source.write_text('''#include <stdio.h>
#include <string.h>
int pam_sm_authenticate(void *pamh, int flags, int argc, const char **argv) {
    (void)pamh; (void)flags;
    if (argc != 3) return 7;
    FILE *log = fopen(argv[2], "a");
    if (!log) return 7;
    fprintf(log, "%s\\n", argv[0]);
    if (fclose(log)) return 7;
    return strcmp(argv[1], "pass") == 0 ? 0 : 7;
}
int pam_sm_setcred(void *pamh, int flags, int argc, const char **argv) {
    (void)pamh; (void)flags; (void)argc; (void)argv; return 0;
}
''')
        cls.mock = cls.root / 'mock.so'
        subprocess.run([cc, '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC',
                        str(source), '-o', str(cls.mock)], check=True, capture_output=True)
        import pwd
        cls.username = pwd.getpwuid(os.getuid()).pw_name.encode()

    def authenticate(self, service, passing):
        log = self.root / 'calls.log'
        log.unlink(missing_ok=True)
        stack = CONFIG.preview_common(COMMON)
        stack = stack.replace('pam_succeed_if.so', str(self.succeed_if))
        for module, role in [('pam_fprintd.so', 'fingerprint'), ('pam_unix.so', 'unix'),
                             ('pam_sss.so', 'sss')]:
            # Preserve the real PAM control fields; replace only module and arguments.
            lines = []
            for line in stack.splitlines():
                if module in line:
                    line = line.split(module, 1)[0] + f'{self.mock} {role} '
                    line += ('pass' if role in passing else 'fail') + f' {log}'
                lines.append(line)
            stack = '\n'.join(lines) + '\n'
        # Capabilities do not affect auth routing, and should not touch the test process.
        stack = '\n'.join(line for line in stack.splitlines() if 'pam_cap.so' not in line) + '\n'
        (self.root / service).write_text(stack)
        callback = Conversation.CALLBACK(lambda *_: 19)  # PAM_CONV_ERR
        conv = Conversation(callback, None)
        handle = ctypes.c_void_p()
        status = self.pam.pam_start_confdir(service.encode(), self.username,
            ctypes.byref(conv), os.fsencode(self.root), ctypes.byref(handle))
        if status == 4:  # PAM_SYSTEM_ERR: isolated PAM/audit denied by build sandbox
            if handle:
                self.pam.pam_end(handle, status)
            self.skipTest('Environment refuses isolated PAM initialization (PAM_SYSTEM_ERR)')
        self.assertEqual(status, 0, 'isolated PAM service must initialize')
        try:
            status = self.pam.pam_authenticate(handle, 0)
        finally:
            self.pam.pam_end(handle, status)
        if status == 4:
            self.skipTest('Environment refuses PAM authentication/audit (PAM_SYSTEM_ERR)')
        return status, log.read_text().splitlines() if log.exists() else []

    def test_password_service_never_uses_fingerprint(self):
        for passing, success, calls in [
            ({'fingerprint'}, False, ['unix', 'sss']),
            ({'unix'}, True, ['unix']),
            ({'sss'}, True, ['unix', 'sss']),
            (set(), False, ['unix', 'sss']),
        ]:
            with self.subTest(passing=passing):
                status, actual_calls = self.authenticate('gdm-password', passing)
                self.assertEqual(status == 0, success)
                self.assertEqual(actual_calls, calls)

    def test_other_services_keep_fingerprint_and_password_fallback(self):
        for passing, success, calls in [
            ({'fingerprint'}, True, ['fingerprint']),
            ({'unix'}, True, ['fingerprint', 'unix']),
            ({'sss'}, True, ['fingerprint', 'unix', 'sss']),
            (set(), False, ['fingerprint', 'unix', 'sss']),
        ]:
            with self.subTest(passing=passing):
                status, actual_calls = self.authenticate('sudo', passing)
                self.assertEqual(status == 0, success)
                self.assertEqual(actual_calls, calls)


if __name__ == '__main__':
    unittest.main(verbosity=2)
