# picox86: portable core, PC build and tests

The x86 core (`cpu/`) and the PC/XT machine around it (`machine/`) are plain
C11 with no Pico SDK dependency. They are developed and tested on a PC first;
the firmware builds the same sources.

```
cpu/        8086/8088 core with an optional 80186 mode (i8086.h / i8086.c)
machine/    PC/XT: 8259 PIC, 8253 PIT, 8237 DMA, 8255 PPI + keyboard,
            CGA registers, 765 floppy controller (pc.h is the API)
host/       PC programs: pcemu (runs the machine), sst_runner (CPU tests)
tests/      fetch_sst.py / fetch_186.py download the CPU test vectors
tools/      fetch_sw.py downloads GLaBIOS and FreeDOS into sw/
picox86/    Pico firmware (DVI output; still the old core for now)
build.ps1   builds everything on Windows; build.sh on Linux/macOS
```

## Build

```
.\build.ps1                 # Windows: PC tools + Pico 2 firmware
.\build.ps1 -Board all      # firmware for Pico and Pico 2
./build.sh                  # Linux/macOS
```

Needed: the Raspberry Pi Pico VS Code extension installed once (it puts
CMake, Ninja, the SDK and the ARM compiler in `~/.pico-sdk`; VS Code itself
need not run), plus a C compiler for the PC tools (Visual Studio 2022 with
C++ on Windows, gcc or clang elsewhere). `picox86/pico_env.cmake` finds the
SDK and tools; without the extension it uses `arm-none-eabi-gcc` from the
PATH and downloads the SDK once into `.deps/`.

By hand, the PC tools are `cmake -S host -B host/build` then
`cmake --build host/build --config Release`.

## Run DOS on the PC: pcemu

```
python tools/fetch_sw.py    # GLaBIOS 0.4.2 + FreeDOS 1.4 floppies into sw/ (~24 MB)
host\build\Release\pcemu --bios sw\glabios\GLABIOS_0.4.2_8X.ROM --fda sw\freedos\720k\x86BOOT.img
```

That opens the CGA screen in the console, at real 4.77 MHz speed (`--turbo`
runs as fast as the PC can, `--cpu 186` makes it an 80186). F12 quits. The
FreeDOS floppy boots into its installer; answer N to get the `A:\>` prompt.
Floppy writes stay in memory unless `--write` is given.

Headless, for tests and scripts: run N emulated seconds, typing on the way,
then print the screen.

```
pcemu --bios ... --fda ... --headless 480 --keys-at 120 --keys "n\n\w300;ver\nmem\n"
```

`--break SEG:OFF` stops at an address and prints the registers and the last
32 instruction addresses; `--post` prints port 80h POST codes. The BIOS's
`.lst` listings in `sw/glabios/` map addresses to its source.

## CPU tests

[SingleStepTests](https://github.com/SingleStepTests) record thousands of
executions per opcode on real CPUs: registers, memory and flags before and
after. The runner reads the `.json.gz` files directly.

```
python tests/fetch_sst.py            # 8088 v2, ~726 MB (or name some opcodes)
python tests/fetch_186.py            # 80186 vectors, ~45 MB download
host\build\Release\sst_runner tests\sst\v2
host\build\Release\sst_runner --cpu 186 tests\sst\186
host\build\Release\sst_runner --only 80.,F6. -n 10 tests\sst\v2
```

Each file prints `passed/total ok|FAIL`. A failing test prints its bytes, the
initial registers, and every register, flag (masked with the undefined flags
from `metadata.json`) and memory byte that differs. After a download, re-run
`cmake`; `ctest --test-dir host/build -C Release` then runs both suites.

There is no published 80186 suite yet, so `fetch_186.py` converts the 80286
real-mode suite's tests of the instructions the 186 added (PUSHA/POPA, BOUND,
PUSH/IMUL imm, INS/OUTS, shifts by imm8, ENTER/LEAVE, masked shift counts),
dropping the few that depend on 286-only behaviour.

## Status

- CPU: the full 8088 instruction set passes all 3,007,000 tests of
  SingleStepTests 8088 v2; the 186 mode passes all 211,823 derived tests.
  Timing is an estimate (about 4 clocks per bus access), not cycle-exact.
- Machine: GLaBIOS passes its POST with no errors; FreeDOS 1.4 boots from
  floppy to `A:\>`, as an 8088 or an 80186.
- Not yet: hard disk, CGA graphics modes in pcemu, the speaker in pcemu, and
  the Pico port of the machine (`picox86/` still runs the old core).
