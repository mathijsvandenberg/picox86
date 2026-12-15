#!/usr/bin/env bash
# =============================================================================
#  bios/build.sh -- assemble picox86's BIOS from xtbios_src.s.
#
#  xtbios_src.s is the Gertie board's BIOS (a PC/XT BIOS for an FPGA 5160
#  clone), kept here as picox86's own copy. picox86 builds it with PICOX86
#  defined; what that changes is under .ifdef PICOX86 in the source:
#    - memory is probed in 16 KB blocks instead of a fixed 640 KB: without the
#      PSRAM the PC gets what the Pico's own RAM leaves
#    - no USB host controller: the hard disk line says None
#    - port 61h is written with the keyboard clock on, as an XT's BIOS does
#    - the name on the POST screen
#
#  Output, both committed so the firmware builds without an x86 assembler:
#    picox86_bios.bin  the 24 KB ROM (F000:A000-FFFF), built into the firmware
#    picox86_bios.64k  the same as a 64 KB F-segment image, for the BIOS slot
#                      of GertieBoardLoader (a BIOS it serves wins over the
#                      built-in one)
#
#  Needs GNU as/ld for i386 and python3: run it on Linux, or from Windows in
#  WSL:   wsl bash bios/build.sh
# =============================================================================
set -euo pipefail

cd "$(dirname "$0")"

SRC=xtbios_src.s
BIN=picox86_bios.bin
K64=picox86_bios.64k
ROMSZ=24576
ROMOFF=0xA000

# Build stamp shown by the BIOS: the picox86 commit, + if bios/ has changes.
# (safe.directory and autocrlf: a Windows checkout seen from WSL.)
gitq() { git -c safe.directory='*' -c core.autocrlf=true -c core.fileMode=false "$@"; }
GITHASH="$(gitq rev-parse --short=7 HEAD 2>/dev/null || echo 0000000)"
[ -z "$(gitq status --porcelain -- . 2>/dev/null)" ] || GITHASH="$GITHASH+"
printf 'b_git:    .asciz "%s"\n' "$GITHASH" > gitver.inc
echo "== build stamp $GITHASH =="

echo "== checking .equ ordering =="
python3 tools_equcheck.py "$SRC"

echo "== assembling $SRC for picox86 =="
as --32 --defsym PICOX86=1 "$SRC" -o picox86_bios.o
ld -m elf_i386 -Ttext=$ROMOFF --section-start=.reset=0xFFF0 \
   --section-start=.font_rom=0xFA6E \
   --section-start=.rtdata=0xF880 \
   --oformat=binary -e _post picox86_bios.o -o "$BIN"
rm -f picox86_bios.o

sz=$(wc -c < "$BIN")
[ "$sz" -eq "$ROMSZ" ] || { echo "FAIL: $BIN is $sz bytes, expected $ROMSZ"; exit 1; }
echo "   $BIN = $sz bytes"

echo "== expanding to 64 KB =="
python3 make64k.py "$BIN" -o "$K64"

echo "== verifying =="
python3 - "$BIN" "$K64" "$ROMOFF" <<'PY'
import sys
b = open(sys.argv[1], 'rb').read()
d = open(sys.argv[2], 'rb').read()
off = int(sys.argv[3], 0)
fails = []
if len(d) != 65536:                 fails.append("the .64k is not 64 KB")
if d[off:0x10000] != b:             fails.append("image is not at the top of the F segment")
if d[0xFFF0:0xFFF2] != b'\xea\x00': fails.append("reset vector at 0xFFF0 is not a far jump")
if d[0xFA6E:0xFA6E + 1024] != open("font8x8.bin", "rb").read()[:1024]:
    fails.append("8x8 font is not at F000:FA6E")
if b"for picox86" not in b:         fails.append("not the picox86 build (PICOX86 not defined?)")
if fails:
    print("BUILD FAILED:")
    for f in fails:
        print("   -", f)
    sys.exit(1)
print("   64 KB image OK")
PY

echo
echo "BUILD OK -> bios/$BIN + bios/$K64"
