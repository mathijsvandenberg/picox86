# picox86 host build

The x86 core in `cpu/` is plain C11 with no Pico SDK dependency. It is
developed and tested on a PC first, then the same sources go into the
firmware.

```
cpu/            portable 8086/8088 core (i8086.h / i8086.c)
host/           PC build: SingleStepTests runner (+ later: a PC front-end)
tests/          fetch_sst.py downloads the CPU test suite into tests/sst/
picox86/        current Pico firmware (DVI output, old core)
```

## Build (Windows, Visual Studio 2022)

From a *Developer PowerShell for VS 2022* (or any shell with `cmake`):

```
cmake -S host -B host/build
cmake --build host/build --config Release
```

On Linux/macOS the same commands work with gcc or clang.

## Test against SingleStepTests 8088

[SingleStepTests/8088](https://github.com/SingleStepTests/8088) records
thousands of executions per opcode on a real 8088: registers, memory and
flags before and after. The runner reads the `.json.gz` files directly.

```
python tests/fetch_sst.py            # all of v2, ~726 MB
python tests/fetch_sst.py 00 80 F6   # or just some opcodes
host/build/Release/sst_runner tests/sst/v2
host/build/Release/sst_runner --only 80.,F6. -n 10 tests/sst/v2
```

Each file prints `passed/total ok|FAIL`, or `unimplemented`. A failing test
prints its bytes, the initial registers, and every register, flag (with the
undefined-flag mask from `metadata.json`) and memory byte that differs.
After the download, re-run `cmake` and `ctest --test-dir host/build -C Release`
runs the whole suite.

## Status of the core

The complete 8088 instruction set passes all 3,007,000 tests in
SingleStepTests/8088 v2 (323 files), including the flags a divide error
leaves behind. Remaining TODO (see the header of `cpu/i8086.c`): an 80186
mode, and cycle-exact timing.
