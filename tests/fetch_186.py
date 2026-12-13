#!/usr/bin/env python3
"""Build 80186 test vectors for host/sst_runner from the 80286 real-mode suite.

    python tests/fetch_186.py            # download + convert (~45 MB download)
    python tests/fetch_186.py --list     # show what would be fetched

There is no published 80186 suite yet (the SingleStepTests/80186 repository is
still empty), but the 80286 real-mode suite covers every instruction the 186
added, recorded on real hardware: PUSHA/POPA, BOUND, PUSH imm, IMUL imm,
INS/OUTS, shift/rotate by immediate, ENTER/LEAVE, plus D2/D3 (shift counts
masked to 5 bits, as on the 186).

The 286 files use the binary MOO format. This script parses them and writes the
same gzipped JSON layout as the 8088 v2 suite, adjusted for the 186:

  - final IP minus 1: the 286 tests stop after an injected HLT;
  - FLAGS bits 12-15 set (the 286 clears them in real mode, the 186 does not),
    also in FLAGS images pushed by an exception;
  - addresses folded to 20 bits (the 186 has no A20 line / HMA);
  - tests dropped when they rely on 286-only behaviour: exception 12/13
    (segment overrun at offset FFFF), two addresses that fold together, or
    one of the SKIP entries below.

Files go to tests/sst/186 (git-ignored); the raw MOO files are cached in
tests/sst/286. Run the result with:  sst_runner --cpu 186 tests/sst/186

Test data: https://github.com/SingleStepTests/80286 (MIT license), by Daniel
Balsom. MOO format: https://github.com/dbalsom/moo
"""
import argparse
import gzip
import json
import os
import struct
import sys
import urllib.request

REPO = "SingleStepTests/80286"
# main as of 2026-12-13, pinned so results are reproducible. Override with --ref.
REF = "9cfe9fa10a10738dc41c9c3f7c3402ec052d6642"
HEADERS = {"User-Agent": "picox86-fetch-186"}
PREFIXES = ["60.", "61.", "62.", "68.", "69.", "6A.", "6B.", "6C.", "6D.", "6E.", "6F.",
            "C0.", "C1.", "C8.", "C9.", "D2.", "D3."]
REG_ORDER = ["ax", "bx", "cx", "dx", "cs", "ss", "ds", "es", "sp", "bp", "si", "di", "ip", "flags"]
MASK20 = 0xFFFFF
# Individual tests whose result comes from the 286's bus unit, not from the
# instruction set. Keyed by the test's SHA-1 hash.
SKIP = {
    # ENTER E401h,D6h with SP=BP=FFFF: the frame copies read back words the
    # instruction has just pushed at odd addresses, and the 286 returns FF00
    # for a word it wrote as FFFF.
    "e64e6de35ca857a62a8f4ccc2bf991700a564b28": "C8 odd-SP read-after-write",
}


def get(url):
    with urllib.request.urlopen(urllib.request.Request(url, headers=HEADERS)) as r:
        return r.read()


def chunks(mv, off, end):
    """Yield (tag, payload offset, payload length) for the chunks in [off, end)."""
    while off < end:
        tag = bytes(mv[off:off + 4]).decode("ascii")
        n = struct.unpack_from("<I", mv, off + 4)[0]
        yield tag, off + 8, n
        off += 8 + n


def parse_state(mv, off, n):
    st = {"regs": {}, "ram": []}
    for tag, p, ln in chunks(mv, off, off + n):
        if tag == "REGS":
            bits = struct.unpack_from("<H", mv, p)[0]
            p += 2
            for i, name in enumerate(REG_ORDER):
                if bits & (1 << i):
                    st["regs"][name] = struct.unpack_from("<H", mv, p)[0]
                    p += 2
        elif tag == "RAM ":
            cnt = struct.unpack_from("<I", mv, p)[0]
            st["ram"] = [list(struct.unpack_from("<IB", mv, p + 4 + 5 * k)) for k in range(cnt)]
    return st


def parse_moo(data):
    mv = memoryview(data)
    if data[:4] != b"MOO ":
        raise ValueError("not a MOO file")
    for tag, p, n in chunks(mv, 0, len(data)):
        if tag != "TEST":
            continue
        t = {"idx": struct.unpack_from("<I", mv, p)[0]}
        for sub, q, ln in chunks(mv, p + 4, p + n):
            if sub == "NAME":
                k = struct.unpack_from("<I", mv, q)[0]
                t["name"] = bytes(mv[q + 4:q + 4 + k]).decode()
            elif sub == "BYTS":
                k = struct.unpack_from("<I", mv, q)[0]
                t["bytes"] = list(mv[q + 4:q + 4 + k])
            elif sub in ("INIT", "FINA"):
                t["initial" if sub == "INIT" else "final"] = parse_state(mv, q, ln)
            elif sub == "EXCP":
                t["exception"] = {"number": mv[q], "flag_address": struct.unpack_from("<I", mv, q + 1)[0]}
            elif sub == "HASH":
                t["hash"] = bytes(mv[q:q + ln]).hex()
        yield t


def fold(ram):
    """Fold addresses to 20 bits; None if two addresses land on the same byte."""
    out = {}
    for addr, val in ram:
        a = addr & MASK20
        if a in out:
            return None
        out[a] = val
    return out


def convert(t):
    """Return the 186 version of a 286 test, or None to drop it."""
    exc = t.get("exception")
    if t.get("hash") in SKIP:
        return None
    if exc and exc["number"] in (12, 13):
        return None
    ini, fin = t["initial"], t["final"]
    iram, fram = fold(ini["ram"]), fold(fin["ram"])
    if iram is None or fram is None:
        return None
    iregs = dict(ini["regs"])
    fregs = dict(fin["regs"])
    iregs["flags"] |= 0xF002
    ip = (fregs.get("ip", iregs["ip"]) - 1) & 0xFFFF
    fregs.pop("ip", None)
    if ip != iregs["ip"]:
        fregs["ip"] = ip
    if "flags" in fregs:
        fregs["flags"] |= 0xF002
        if fregs["flags"] == iregs["flags"]:
            del fregs["flags"]
    if exc:  # pushed FLAGS image: set bits 12-15 in its high byte
        hi = (exc["flag_address"] + 1) & MASK20
        fram[hi] = fram.get(hi, iram.get(hi, 0)) | 0xF0
        if fram[hi] == iram.get(hi):
            del fram[hi]
    return {
        "name": t.get("name", ""), "bytes": t["bytes"],
        "initial": {"regs": iregs, "ram": [[a, v] for a, v in iram.items()], "queue": []},
        "final": {"regs": fregs, "ram": [[a, v] for a, v in fram.items()], "queue": []},
        "idx": t["idx"], "hash": t.get("hash", ""),
    }


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ref", default=REF, help="git ref of the 80286 repo (default: pinned commit)")
    ap.add_argument("--cache", default=os.path.join(here, "sst", "286"), help="folder for raw MOO files")
    ap.add_argument("--dest", default=os.path.join(here, "sst", "186"), help="output folder")
    ap.add_argument("--list", action="store_true", help="list files and sizes only")
    args = ap.parse_args()

    listing = json.loads(get(f"https://api.github.com/repos/{REPO}/contents/v1_real_mode?ref={args.ref}"))
    files = [f for f in listing if f["type"] == "file" and any(f["name"].startswith(p) for p in PREFIXES)]
    total = sum(f["size"] for f in files)
    print(f"{len(files)} files, {total / 2**20:.1f} MB (ref {args.ref[:12]})")
    if args.list:
        for f in files:
            print(f"  {f['name']:16} {f['size'] / 2**20:7.2f} MB")
        return 0

    os.makedirs(args.cache, exist_ok=True)
    os.makedirs(args.dest, exist_ok=True)
    meta = json.loads(get(f"https://raw.githubusercontent.com/{REPO}/{args.ref}/v1_real_mode/metadata.json"))
    keep = {f["name"].split(".")[0] for f in files}
    meta["opcodes"] = {k: v for k, v in meta["opcodes"].items() if k in keep}
    with open(os.path.join(args.dest, "metadata.json"), "w") as out:
        json.dump(meta, out, indent=1)

    kept = dropped = 0
    for i, f in enumerate(files, 1):
        raw = os.path.join(args.cache, f["name"])
        if not (os.path.exists(raw) and os.path.getsize(raw) == f["size"]):
            print(f"[{i}/{len(files)}] {f['name']} ({f['size'] / 2**20:.1f} MB)", flush=True)
            data = get(f["download_url"])
            if len(data) != f["size"]:
                print(f"  size mismatch: got {len(data)}, expected {f['size']}", file=sys.stderr)
                return 1
            with open(raw + ".part", "wb") as out:
                out.write(data)
            os.replace(raw + ".part", raw)
        tests = []
        for t in parse_moo(gzip.decompress(open(raw, "rb").read())):
            c = convert(t)
            if c is None:
                dropped += 1
            else:
                tests.append(c)
        kept += len(tests)
        dst = os.path.join(args.dest, f["name"].replace(".MOO.gz", ".json.gz"))
        with gzip.open(dst + ".part", "wt") as out:
            json.dump(tests, out, separators=(",", ":"))
        os.replace(dst + ".part", dst)
    print(f"done: {kept} tests kept, {dropped} dropped (286-only behaviour), in {args.dest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
