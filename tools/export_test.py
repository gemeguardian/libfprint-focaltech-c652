# SPDX-License-Identifier: LGPL-2.1-or-later
"""Exercise the real exporter using blank synthetic images, never fingerprints."""
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix="focaltech-export-") as tmp:
    root = Path(tmp)
    image = b"P5\n64 80\n65535\n" + bytes(64 * 80 * 2)
    for label, count in [("right-index", 60), ("right-middle", 20), ("left-index", 20)]:
        folder = root / "dataset" / label
        folder.mkdir(parents=True)
        for i in range(count):
            (folder / f"{i:02d}.pgm").write_bytes(image)
    gallery = root / "gallery"
    gallery.mkdir(mode=0o755)
    old = os.umask(0)
    try:
        result = subprocess.run(
            [binary, str(root / "dataset"), "--export-gallery", str(gallery)],
            capture_output=True, text=True, check=True, timeout=30,
        )
    finally:
        os.umask(old)
    assert len(result.stdout.splitlines()) == 61
    assert stat.S_IMODE(gallery.stat().st_mode) == 0o700
    files = list(gallery.iterdir())
    assert len(files) == 40
    assert all(stat.S_IMODE(p.stat().st_mode) == 0o600 for p in files)
    assert not any(".tmp." in p.name for p in files)
print("actual accuracy_eval export: 40 files at 0600, directory at 0700")
