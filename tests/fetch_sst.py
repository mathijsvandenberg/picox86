#!/usr/bin/env python3
"""Download the SingleStepTests 8088 suite (v2) for host/sst_runner.

    python tests/fetch_sst.py              # everything: 324 files, ~726 MB
    python tests/fetch_sst.py 00 80 F6.0   # only files whose names start like this
    python tests/fetch_sst.py --list       # show files and sizes, download nothing

Files go to tests/sst/v2 (git-ignored). Files already present with the right
size are skipped, so re-running resumes. metadata.json is always fetched.

Test data: https://github.com/SingleStepTests/8088 (MIT license), by Daniel
Balsom using Arduino8088 and MartyPC.
"""
import argparse
import json
import os
import sys
import urllib.request

REPO = "SingleStepTests/8088"
# main as of 2026-12-03, pinned so results are reproducible. Override with --ref.
REF = "8c57917bdb99550f4e3a1f90cef0d0f499f6aaf9"
HEADERS = {"User-Agent": "picox86-fetch-sst"}


def get(url):
    with urllib.request.urlopen(urllib.request.Request(url, headers=HEADERS)) as r:
        return r.read()


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("only", nargs="*", help="file-name prefixes, e.g. 00 80. F6.3")
    ap.add_argument("--ref", default=REF, help="git ref of the test repo (default: pinned commit)")
    ap.add_argument("--dest", default=os.path.join(here, "sst", "v2"), help="output folder")
    ap.add_argument("--list", action="store_true", help="list files and sizes only")
    args = ap.parse_args()

    listing = json.loads(get(f"https://api.github.com/repos/{REPO}/contents/v2?ref={args.ref}"))
    prefixes = [p.upper() for p in args.only]
    files = [f for f in listing if f["type"] == "file" and
             (f["name"] == "metadata.json" or not prefixes or
              any(f["name"].upper().startswith(p) for p in prefixes))]
    total = sum(f["size"] for f in files)
    print(f"{len(files)} files, {total / 2**20:.1f} MB (ref {args.ref[:12]})")

    if args.list:
        for f in files:
            print(f"  {f['name']:16} {f['size'] / 2**20:7.2f} MB")
        return 0

    os.makedirs(args.dest, exist_ok=True)
    done = 0
    for i, f in enumerate(files, 1):
        path = os.path.join(args.dest, f["name"])
        if os.path.exists(path) and os.path.getsize(path) == f["size"]:
            done += f["size"]
            continue
        print(f"[{i}/{len(files)}] {f['name']} ({f['size'] / 2**20:.1f} MB)", flush=True)
        data = get(f["download_url"])
        if len(data) != f["size"]:
            print(f"  size mismatch: got {len(data)}, expected {f['size']}", file=sys.stderr)
            return 1
        with open(path + ".part", "wb") as out:
            out.write(data)
        os.replace(path + ".part", path)
        done += f["size"]
    print(f"done: {done / 2**20:.1f} MB in {args.dest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
