#!/usr/bin/env python3
"""Generate SHA256SUMS.txt for 3DS OCR GitHub Release assets."""

from __future__ import annotations

import hashlib
import os
import sys
from typing import List


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def main(argv: List[str]) -> int:
    if len(argv) < 2:
        print("Usage: generate_release_checksums.py <asset_path_or_dir> [...]", file=sys.stderr)
        return 2

    files: List[str] = []
    for arg in argv[1:]:
        if os.path.isdir(arg):
            for name in sorted(os.listdir(arg)):
                full = os.path.join(arg, name)
                if os.path.isfile(full) and name.lower() != "sha256sums.txt":
                    files.append(full)
        elif os.path.isfile(arg):
            files.append(arg)

    for path in files:
        digest = sha256_file(path)
        print(f"{digest}  {os.path.basename(path)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
