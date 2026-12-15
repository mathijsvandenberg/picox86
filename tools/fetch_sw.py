#!/usr/bin/env python3
"""Download the DOS the emulator boots by default: FreeDOS.

    python tools/fetch_sw.py           # everything (~24 MB download)
    python tools/fetch_sw.py --list    # show what would be fetched

Files go to sw/ (git-ignored), checked against pinned SHA-256 hashes:

  sw/freedos/FD14-FloppyEdition.zip  FreeDOS 1.4 floppy edition
  sw/freedos/<size>/*.img          its disk images, unpacked

FreeDOS: https://www.freedos.org (GPL and other free licenses).
It is not redistributed in this repository; this script fetches it.
(The BIOS is picox86's own, in bios/.)
"""
import argparse
import hashlib
import os
import sys
import urllib.request
import zipfile

HEADERS = {"User-Agent": "picox86-fetch-sw"}
FREEDOS = "https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/distributions/1.4/"

# (url, path under sw/, sha256)
FILES = [
    (FREEDOS + "FD14-FloppyEdition.zip", "freedos/FD14-FloppyEdition.zip",
     "45b1fa7c52dd996c3bfa5e352ffcd410781b952a6ad629f15a4c9ec4bbaefc5a"),
]


def get(url):
    with urllib.request.urlopen(urllib.request.Request(url, headers=HEADERS)) as r:
        return r.read()


def main():
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "sw")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dest", default=os.path.normpath(root), help="output folder (default: sw/)")
    ap.add_argument("--list", action="store_true", help="list the files only")
    args = ap.parse_args()

    if args.list:
        for url, rel, _ in FILES:
            print(f"  {rel:40} {url}")
        return 0

    for url, rel, sha in FILES:
        path = os.path.join(args.dest, rel)
        if os.path.exists(path) and (sha is None or
                                     hashlib.sha256(open(path, "rb").read()).hexdigest() == sha):
            continue
        print(f"{rel} <- {url}", flush=True)
        data = get(url)
        digest = hashlib.sha256(data).hexdigest()
        if sha and digest != sha:
            print(f"  sha256 mismatch: got {digest}, expected {sha}", file=sys.stderr)
            return 1
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path + ".part", "wb") as out:
            out.write(data)
        os.replace(path + ".part", path)

    # Unpack the floppy images (only *.img; nothing in the zip is executed here).
    zpath = os.path.join(args.dest, "freedos", "FD14-FloppyEdition.zip")
    with zipfile.ZipFile(zpath) as z:
        for name in z.namelist():
            if not name.lower().endswith(".img") or ".." in name or name.startswith(("/", "\\")):
                continue
            out = os.path.join(args.dest, "freedos", *name.split("/"))
            if os.path.exists(out) and os.path.getsize(out) == z.getinfo(name).file_size:
                continue
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with z.open(name) as src, open(out, "wb") as dst:
                dst.write(src.read())
    print(f"done: {args.dest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
