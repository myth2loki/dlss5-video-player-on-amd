#!/usr/bin/env python3
"""Fetch the photographic masters the `n_*` corpus is cut from.

They are not committed: 27 MB of JPEG for a test asset is not something a
reviewer should pull, and Wikimedia already serves them by a stable URL. What is
committed is this file - the URL, the licence, and the sha256 the bytes must
have - so a plate cannot silently become a different photograph between two
runs, which would quietly invalidate every number measured on it.

    python fetch_plates.py           # download what is missing
    python fetch_plates.py --check   # verify only, exit 1 if anything is off
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
PLATES = os.path.join(HERE, "plates")

# sha256 of the original file as served by Wikimedia, not of a re-encode.
PLATES_META = [
    {
        "file": "rock.jpg",
        "sha256": "9ef5ef3cfc1a632a43289de9793178648c8c767e82beb4555975a699cad93d27",
        "size": (6000, 3797),
        "url": "https://upload.wikimedia.org/wikipedia/commons/8/81/"
               "Granite_rocks_on_the_coast_of_Curieuse_Island_-_Seychelles_-_02.jpg",
        "title": "Granite rocks on the coast of Curieuse Island - Seychelles - 02",
        "author": "Jason Raiche",
        "licence": "CC BY-SA 4.0",
    },
    {
        "file": "feather.jpg",
        "sha256": "fd3269d44ce5e3e6a91a55ac5f8b516349784f5482cc975e0450a10319c100a8",
        "size": (5472, 3080),
        "url": "https://upload.wikimedia.org/wikipedia/commons/2/24/"
               "Close_up_of_a_feather.jpg",
        "title": "Close up of a feather",
        "author": "Webbinmaine",
        "licence": "CC BY-SA 4.0",
    },
]

UA = {"User-Agent": "dlss5-corpus-builder/1.0 (local benchmark tooling)"}


def digest(path: str) -> str:
    hasher = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            hasher.update(block)
    return hasher.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true",
                    help="verify the plates already on disk and change nothing")
    args = ap.parse_args()
    os.makedirs(PLATES, exist_ok=True)

    failures = 0
    for plate in PLATES_META:
        path = os.path.join(PLATES, plate["file"])
        if os.path.isfile(path):
            if digest(path) != plate["sha256"]:
                if args.check:
                    print(f"FAIL {plate['file']}: sha256 differs from the pinned one")
                    failures += 1
                    continue
                print(f"{plate['file']}: sha256 differs, refetching")
                os.remove(path)
            else:
                print(f"ok   {plate['file']}  {plate['size'][0]}x{plate['size'][1]}"
                      f"  {plate['licence']}")
                continue
        if args.check:
            print(f"FAIL {plate['file']}: missing")
            failures += 1
            continue
        print(f"get  {plate['file']}  {plate['url']}")
        request = urllib.request.Request(plate["url"], headers=UA)
        with urllib.request.urlopen(request, timeout=300) as response, \
                open(path + ".part", "wb") as handle:
            shutil.copyfileobj(response, handle)
        if digest(path + ".part") != plate["sha256"]:
            os.remove(path + ".part")
            raise SystemExit(f"{plate['file']}: downloaded bytes do not match the "
                             f"pinned sha256 - the URL now serves something else")
        os.replace(path + ".part", path)
        print(f"ok   {plate['file']}  {plate['title']} ({plate['author']}, "
              f"{plate['licence']})")
    if failures:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
