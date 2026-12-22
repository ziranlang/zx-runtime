"""A refused image says what to do, and names the exact fault behind it."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SPEC = Path(os.environ.get('ZX_SPEC_DIR', ROOT / '.deps/spec')).resolve()
READER = Path(os.environ.get('BUILD_DIR', ROOT / 'build')).resolve() / 'reader'
sys.path.insert(0, str(SPEC / 'tests'))
from intrinsic_fixtures import fixtures

OLDER = 'ziran: this app was built with an older Ziran. '
NEWER = 'ziran: this app was built with a newer Ziran, or its file is damaged. '
UNCLEAR = "ziran: this app's file is damaged, or it was built with another Ziran. "


def refusal(path, data, *mode):
    path.write_bytes(data)
    result = subprocess.run([READER, path, *mode], capture_output=True, text=True, timeout=15)
    if result.returncode == 0:
        return None
    assert result.returncode == 1 and result.stderr.startswith('ziran: '), result
    return result.stderr


def header(data, revision=None, features=None):
    fields = list(struct.unpack('<4sIII', data[:16]))
    fields[1] = fields[1] if revision is None else revision
    fields[3] = fields[3] if features is None else features
    return struct.pack('<4sIII', *fields) + data[16:]


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / 'app.zx'
    images = [(name, data) for name, valid, data in fixtures() if not valid]
    good = next(data for name, valid, data in fixtures() if valid)

    def check(what, data, text, fault, *mode):
        message = refusal(path, data, *mode)
        assert message and message.startswith(text) and f'({fault}' in message, (what, message)
        assert message.endswith(')\n'), (what, message)

    retired = [(name, data) for name, data in images if 'reserved-builtin-' in name]
    assert retired
    for name, data in retired:
        check(name, data, OLDER, 'ZX01 invalid builtin at byte ')
        check(name, data, OLDER, 'ZX01 invalid builtin at byte ', '--resident-decode')
    for name, data in images:
        if 'builtin-bound-' in name:
            check(name, data, UNCLEAR, 'ZX01 invalid builtin at byte ')
    for features in (0, 1, 3):
        check(features, header(good, features=features), OLDER, 'ZX01 unsupported features')
    check('later feature', header(good, features=15), NEWER, 'ZX01 unsupported features')
    check('later revision', header(good, revision=9), NEWER,
          'ZX01 made by a newer version, or damaged (image revision 9)')
    check('other format', b'ZX04' + good[4:], UNCLEAR, 'expected a ZX01 image')
    check('header only', good[:12], UNCLEAR, 'truncated ZX image')
    check('cut short', good[:-4], UNCLEAR, 'ZX01 size mismatch')
    check('text file', b'export default 1;\n', 'ziran: this file is not a Ziran app',
          'expected a ZX01 image')

    # Damage must not pass for age: only a retired number or an earlier format does.
    refused = 0
    for at in range(16, len(good)):
        for flip in (0x01, 0x80, 0xff):
            data = bytearray(good)
            data[at] ^= flip
            message = refusal(path, bytes(data), '--resident-decode')
            if message is None or not message.startswith(OLDER):
                refused += message is not None
                continue
            assert 'invalid builtin' in message or 'retired guard' in message, (at, message)
    assert refused
print(f'PASS {len(retired)} retired numbers and earlier formats are called older; '
      f'{refused} damaged images are not')
