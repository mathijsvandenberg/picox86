# picox86: portable core, PC build, Pico firmware and tests

The x86 core (`cpu/`) and the PC/XT machine around it (`machine/`) are plain
C11 with no Pico SDK dependency. They are developed and tested on a PC first;
the firmware runs the same sources on the Pico and Pico 2.

```
cpu/        8086/8088 core with an optional 80186 mode (i8086.h / i8086.c)
machine/    PC/XT: 8259 PIC, 8253 PIT, 8237 DMA, 8255 PPI + keyboard,
            CGA registers, 765 floppy controller, an optional EGA (ega.c),
            RAM paged from a backing store (paging.c); pc.h is the API;
            term.c turns serial terminal input into keystrokes
host/       PC programs: pcemu (runs the machine), sst_runner (CPU tests),
            cga_test, ega_test and term_test (the firmware's screen and
            keyboard), clock_test (CPU clock vs timer)
tests/      fetch_sst.py / fetch_186.py download the CPU test vectors
tools/      fetch_sw.py downloads GLaBIOS and FreeDOS into sw/
picox86/    Pico firmware: firmware.c (the PC on core 0), cga_render.c
            (its screen as DVI on core 1), libdvi (PicoDVI)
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

## Run it on a Pico

`build.ps1` (or `build.sh`) makes `picox86/build-pico2/picox86.uf2`; with
`-Board pico` (`./build.sh pico`) or `-Board all` also the RP2040 version in
`picox86/build-pico/`. The BIOS (GLaBIOS 8X) and a floppy (FreeDOS 1.4,
720K) are built into the UF2; the build downloads them with
`tools/fetch_sw.py` if `sw/` is empty. Hold BOOTSEL while plugging the Pico
in and copy the UF2 onto the drive that appears.

- **Screen**: DVI 640x480 at 60 Hz. CGA text in 80 and 40 columns with the
  16 colours, blinking and the cursor, and both CGA graphics modes (320x200
  in 4 colours, 640x200 mono). The default pin layout is this project's
  board: TMDS pairs on GPIO 20/21, 18/19, 16/17 and the clock on 10/11.
  Other boards: `-DPICOX86_DVI_CONFIG=pico_sock_cfg` (Pico DVI Sock),
  `pimoroni_demo_hdmi_cfg`, ... (see `picox86/common_dvi_pin_configs.h`).
- **Keyboard**: a serial terminal (PuTTY, Windows Terminal, minicom) on the
  Pico's first USB serial port (the second is for GertieBoardLoader, below).
  `-DPICOX86_STDIO_UART=ON` adds UART0 (GPIO 0 TX,
  GPIO 1 RX, 115200 baud); it is off because the picox86 board has its SPI
  flash on GPIO 0-3.
  Letters, Ctrl and Alt combinations, arrows, Home/End/PgUp/PgDn,
  Insert/Delete and F1-F12 arrive as XT keystrokes. **Ctrl-]** and a letter
  talk to the firmware: `d` prints the text screen on the terminal, `r`
  restarts the PC (fetching the BIOS and floppy from GertieBoardLoader again),
  `t` is the turbo button: it steps the CPU clock through
  4.77, 8, 10, 16 MHz and max, `s` reports the clock, whether the PC keeps
  real time, and RAM.
- **Speed**: the CPU loop and a copy of the BIOS run from RAM (from flash
  they would wait on its 16 KB cache). The CPU clock starts at max: as fast
  as the chip keeps up with, measured as it runs. Whatever the clock, the
  timer chip keeps a real XT's 1.19 MHz, so the DOS clock and timing loops
  that use the timer stay right. The BIOS self-test always runs at 4.77 MHz,
  as on many turbo XTs: GLaBIOS times a DMA check with CPU loops and fails
  it above ~15 MHz. `-DPICOX86_CPU_SPEED=10` (or 4.77, 8, 16) sets another
  power-on clock.
- **GertieBoardLoader**: the Pico's second USB serial port speaks the Gertie
  board's floppy link, so
  [GertieBoardLoader](https://github.com/mathijsvandenberg/GertieBoardLoader)
  serves picox86 as it serves the Gertie board: the BIOS from its BIOS slot
  (fetched at power-on and on Ctrl-] r, mapped writable like the Gertie
  board's PSRAM copy), drive A: sector by sector from its floppy image, writes
  included, and the Gertie BIOS's POST messages in its log. Pick the
  "picox86" cable in the loader; it raises DTR when it opens the port, which
  is how picox86 knows it is there. At power-on picox86 waits up to 4 s for
  it; without it, or if the loader does not answer, it boots the built-in
  BIOS and floppy. The loader's BIOS can be a Gertie board image
  (`gertieboard_picox86_bios.64k`, the Gertie BIOS built for picox86 by
  `tools/mkbios_picox86.sh` in the gertieboard repository) or a plain ROM
  such as GLaBIOS. The 765 does the Gertie BIOS's non-DMA transfers.
- **PSRAM**: the board's 8 MB APS6404L (CS GP7, SCK GP5, SIO0-3 on GP6,
  8, 9, 4), driven in SPI mode by PIO (`psram.c`). At power-on picox86
  checks its ID and tries clock dividers with a data test, then keeps the
  PC's 640 KB in it, paged through 4 KB frames of the Pico's own RAM (35 on
  a Pico 2 beside a 256 KB EGA): resident pages run at full speed, a missing
  one is fetched, and a written one goes back when it is evicted. `Ctrl-] s`
  and the loader's log show what the test found and the page counts.
- **EGA**: mode 0Dh (320x200, 16 of 64 colours) and 0Eh (640x200) beside
  the CGA, as on the Gertie board: write modes 0-2, read modes 0-1, the
  latches, set/reset, rotate and logic functions, bit mask, palette,
  overscan, plane enable, pel panning, start address and offset. The Gertie
  BIOS drives it (GLaBIOS knows no EGA). 256 KB with the PSRAM, 64 KB with
  a loader BIOS but no PSRAM, none with the built-in GLaBIOS.
- **RAM** without the PSRAM: what is free after the firmware, the BIOS and
  the EGA, in 16 KB steps: 400 KB on a Pico 2 with GLaBIOS (320 KB with the
  Gertie BIOS and its 64 KB EGA), 144 KB on a Pico. FreeDOS's installer
  floppy needs 176 KB, so it boots on a Pico only with the PSRAM; DOS 3.3
  fits with ~100 KB free.
- **Built-in floppy**: write-protected, as it lives in flash. With
  `-DPICOX86_FLOPPY_WRITES=ON` writes are saved into the flash copy
  (not yet tried on hardware). Another image: `-DPICOX86_FLOPPY=path`
  (720K and 1.44M fit; empty for no disk).
- **Other options**: `-DPICOX86_CPU=8088` (default 186),
  `-DPICOX86_SPEAKER_PIN=n` puts the PC speaker on a GPIO as a square wave.
- The LED shows the floppy motor. If the CPU meets an instruction it does not
  know, the bottom line of the screen says where.

`cga_test` checks the screen code on a PC: it runs `cga_render.c` with a C
model of the TMDS encoder in every mode and compares pixels with a CGA's.
`pcemu --png FILE` saves the same picture after a headless run, which shows
what the Pico would put on the monitor. `term_test` checks the keyboard
translation.

## Run DOS on the PC: pcemu

```
python tools/fetch_sw.py    # GLaBIOS 0.4.2 + FreeDOS 1.4 floppies into sw/ (~24 MB)
host\build\Release\pcemu --bios sw\glabios\GLABIOS_0.4.2_8X.ROM --fda sw\freedos\720k\x86BOOT.img
```

That opens the CGA screen in the console, at real 4.77 MHz speed (`--turbo`
runs as fast as the PC can, `--cpu 186` makes it an 80186, `--mhz 16` clocks
the CPU at 16 MHz with the timer at XT speed, as on the Pico). F12 quits. The
FreeDOS floppy boots into its installer; answer N to get the `A:\>` prompt.
Floppy writes stay in memory unless `--write` is given.

Headless, for tests and scripts: run N emulated seconds, typing on the way,
then print the screen.

```
pcemu --bios ... --fda ... --headless 480 --keys-at 120 --keys "n\n\w300;ver\nmem\n"
```

It ends with how fast this PC ran the emulated CPU (`\d` in `--keys` is
Ctrl-Alt-Del).

`--break SEG:OFF` stops at an address and prints the registers and the last
32 instruction addresses; `--post` prints port 80h POST codes and the Gertie
BIOS's POST messages (port 3F6), and flags any byte sent outside a message
frame (GertieBoardLoader would take a stray 33 for the start of a frame).
`--ega` adds a 256 KB EGA, `--paged N` keeps the RAM behind N 4 KB frames
as the Pico does with its PSRAM (`--post` prints the page counts and the
EGA registers). `--bios-rw` maps the BIOS writable, which
the Gertie BIOS needs. The BIOS's
`.lst` listings in `sw/glabios/` map addresses to its source. To try the
Pico 2's setup: `--cpu 186 --ram 416 --readonly --mhz 16 --png screen.png`.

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
`cmake`; `ctest --test-dir host/build -C Release` then runs both suites, plus
`cga_test`, `term_test` and `clock_test` (which need no download).

There is no published 80186 suite yet, so `fetch_186.py` converts the 80286
real-mode suite's tests of the instructions the 186 added (PUSHA/POPA, BOUND,
PUSH/IMUL imm, INS/OUTS, shifts by imm8, ENTER/LEAVE, masked shift counts),
dropping the few that depend on 286-only behaviour.

## Status

- CPU: the full 8088 instruction set passes all 3,007,000 tests of
  SingleStepTests 8088 v2; the 186 mode passes all 211,823 derived tests.
  Timing is an estimate (about 4 clocks per bus access), not cycle-exact.
- Machine: GLaBIOS passes its POST with no errors; FreeDOS 1.4 boots from
  floppy to `A:\>`, as an 8088 or an 80186. The EGA passes `ega_test` and
  the Gertie board's EGATEST, and runs King's Quest (AGI) in mode 0Dh with
  the Gertie BIOS, also with the RAM paged through 36 frames (`--paged`).
- Pico firmware: boots FreeDOS on a Pico 2 (the first version, which ran
  the CPU from flash, was too slow there). The faster version with the CPU
  loop in RAM is checked on a PC (FreeDOS at 4.77 to 60 MHz, warm reboots),
  not yet on hardware; `Ctrl-] s` shows the speed it gets. The
  GertieBoardLoader link (second USB serial port) is untested on hardware;
  the Gertie BIOS for picox86 boots DOS 3.3 and FreeDOS in pcemu.
- The PSRAM driver is untested on hardware; its power-on test reports what
  it found (`Ctrl-] s`). SPI only: a quad mode would have to shuffle the
  data bits, as SIO0-3 are not on consecutive GPIOs.
- Not yet: hard disk, a USB keyboard, EGA 350-line modes, the speaker in
  pcemu.
