#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""erhai-persist.sh: replace only unset or macOS default computer names; keep user-chosen names."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / 'image/erhai-persist.sh'
STUB_MAC = '02aabbccdd00'
STUB_SUFFIX = STUB_MAC[8:12].upper()

STUBS = {
    'scutil': r'''#!/bin/sh
state="$STUB_STATE"
case "$1" in
--get)
    case "$STUB_SCUTIL_MODE" in
    broken) echo "scutil: SCPreferencesCreate() failed: no such file" >&2; exit 1 ;;
    esac
    if [ -f "$state/$2" ]; then cat "$state/$2"; exit 0; fi
    if [ "$STUB_SCUTIL_MODE" = notset-stdout ]; then echo "$2: not set"; else echo "$2: not set" >&2; fi
    exit 1 ;;
--set)
    printf '%s' "$3" > "$state/$2"
    printf 'set %s=%s\n' "$2" "$3" >> "$state/calls"
    exit 0 ;;
esac
exit 2
''',
    'ioreg': r'''#!/bin/sh
case "$*" in
*IODeviceTree*) printf '  | {\n  |   "mac-address-wifi0" = <%s>\n  | }\n' "$STUB_MAC" ;;
*) printf '  "IOPlatformUUID" = "0123ABCD-0000-0000-0000-000000000000"\n' ;;
esac
''',
    'nvram': r'''#!/bin/sh
case "$1" in
-p) printf 'SystemAudioVolume\t%%40\nboot-args\tx\n' ;;
-f) exit 0 ;;
esac
''',
    'sysctl': '#!/bin/sh\necho 11111111-2222-3333-4444-555555555555\n',
    'sleep': '#!/bin/sh\nkill -TERM $PPID\nexit 0\n',
}

HOST_TOOLS = (
    '/bin/mkdir', '/bin/chmod', '/bin/cat', '/bin/rm', '/bin/mv',
    '/usr/bin/awk', '/usr/bin/sed', '/usr/bin/cut', '/usr/bin/tr',
    '/usr/bin/head', '/usr/bin/touch', '/usr/bin/cmp',
)


def rewrite_script(stub, root):
    mapping = [
        ('/usr/sbin/scutil', f'{stub}/scutil'),
        ('/usr/sbin/ioreg', f'{stub}/ioreg'),
        ('/usr/sbin/nvram', f'{stub}/nvram'),
        ('/usr/sbin/sysctl', f'{stub}/sysctl'),
        ('/bin/sleep', f'{stub}/sleep'),
        ('/private/var/db/erhai-persist', f'{root}/db/erhai-persist'),
        ('/private/var/db/erhai-clock', f'{root}/db/erhai-clock'),
    ]
    for path in HOST_TOOLS:
        if not Path(path).exists():
            resolved = shutil.which(Path(path).name)
            if resolved:
                mapping.append((path, resolved))
    text = SCRIPT.read_text(encoding='utf-8')
    for old, new in mapping:
        text = text.replace(old, new)
    return text


def run_case(name, marked=False, mode='normal'):
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        stub, root, state = tmp / 'stub', tmp / 'root', tmp / 'state'
        for p in (stub, root / 'db', state):
            p.mkdir(parents=True)
        for cmd, body in STUBS.items():
            (stub / cmd).write_text(body, encoding='utf-8')
            (stub / cmd).chmod(0o755)
        if name is not None:
            (state / 'ComputerName').write_text(name, encoding='utf-8')
            (state / 'LocalHostName').write_text('before', encoding='utf-8')
        if marked:
            (root / 'db/erhai-persist').mkdir(mode=0o700)
            (root / 'db/erhai-persist/named').touch()
        (tmp / 'persist.sh').write_text(rewrite_script(stub, root), encoding='utf-8')
        env = {
            'PATH': '/usr/bin:/bin:/usr/sbin:/sbin',
            'LC_ALL': 'C',
            'STUB_STATE': str(state),
            'STUB_MAC': STUB_MAC,
            'STUB_SCUTIL_MODE': mode,
        }
        proc = subprocess.run(['/bin/sh', str(tmp / 'persist.sh')], env=env,
                              capture_output=True, text=True, timeout=30)
        calls = (state / 'calls').read_text(encoding='utf-8').splitlines() if (state / 'calls').exists() else []
        final = (state / 'ComputerName').read_text(encoding='utf-8') if (state / 'ComputerName').exists() else None
        named = (root / 'db/erhai-persist/named').exists()
        return proc.returncode, calls, final, named


class PersistComputerName(unittest.TestCase):
    def test_replaces_unset_and_default_names(self):
        cases = [
            ('unset-stderr', None, 'normal'),
            ('unset-stdout', None, 'notset-stdout'),
            ('empty', '', 'normal'),
            ('whitespace', '   ', 'normal'),
            ('model-mac', 'Mac', 'normal'),
            ('model-air', 'MacBook Air', 'normal'),
            ('conflict-suffix', 'Mac (2)', 'normal'),
            ('setup-typographic-apostrophe', 'erhai\u2019s Mac', 'normal'),
            ('setup-ascii-apostrophe', "erhai's MacBook Pro", 'normal'),
            ('setup-conflict-suffix', "erhai's MacBook Pro (3)", 'normal'),
            ('localhost', 'localhost', 'normal'),
        ]
        want_name = f'OnePlus Pad 2 Pro ({STUB_SUFFIX})'
        want_calls = [
            f'set ComputerName={want_name}',
            f'set LocalHostName=OnePlus-Pad-2-Pro-{STUB_SUFFIX}',
        ]
        for label, before, mode in cases:
            with self.subTest(label):
                rc, calls, final, named = run_case(before, marked=False, mode=mode)
                self.assertEqual(rc, 0)
                self.assertEqual(calls, want_calls)
                self.assertEqual(final, want_name)
                self.assertTrue(named)

    def test_preserves_user_chosen_names_and_marks_done(self):
        for before in (
            'OnePlus Pad 2 Pro',
            'OnePlus Pad 2 Pro (2)',
            'Studio Tablet',
            "Bob's Machine",
            'Mac Studio Desk',
            'unreadable',
        ):
            with self.subTest(before):
                rc, calls, final, named = run_case(before, marked=False)
                self.assertEqual(rc, 0)
                self.assertEqual(calls, [])
                self.assertEqual(final, before)
                self.assertTrue(named)

    def test_existing_marker_never_renames(self):
        for before in ('Mac', None):
            with self.subTest(before=before):
                rc, calls, final, named = run_case(before, marked=True)
                self.assertEqual(rc, 0)
                self.assertEqual(calls, [])
                self.assertEqual(final, before)
                self.assertTrue(named)

    def test_scutil_failure_neither_renames_nor_marks(self):
        rc, calls, final, named = run_case(None, marked=False, mode='broken')
        self.assertEqual(rc, 0)
        self.assertEqual(calls, [])
        self.assertIsNone(final)
        self.assertFalse(named)


if __name__ == '__main__':
    unittest.main()
