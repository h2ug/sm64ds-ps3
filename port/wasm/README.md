# The PS3 version

The PC port expects a small-endian 32-bit machine and the layout Microsoft's compiler makes. The PS3
is neither. So the port is not compiled for the PS3 directly:

1. **C++ to wasm32.** wasi-sdk's clang compiles the port and the decompiled game to one WebAssembly
   module: 32-bit, small-endian, the same on every machine. `tools/wcc.py` and `tools/wlink.py` stand
   in for the Windows compiler and linker and keep the memory layout the port counts on.
2. **wasm to C.** `wasm2c` (WABT) turns the module into C that also runs on a big-endian machine.
   `host_common/w2cgen.py` runs it and makes the result fast enough for the PS3.
3. **C to a program.** The C is compiled for the PS3 with PSL1GHT, together with a host written for
   it: picture, sound, controllers, files, and small programs for the SPUs. The same C with another
   host makes a Linux program, which is where most of the testing happens.

| Folder | What is in it |
|---|---|
| `tools/` | compiler and linker stand-ins |
| `include/`, `host/` | the Windows calls the port makes, on top of WASI |
| `host_common/` | used by both hosts: files, the first start's work, test pictures and scripted input |
| `host_linux/` | the Linux host (SDL2) |
| `host_ps3/` | the PS3 host, the first start's pages, the SPU programs, the package |
| `debug/` | tests and tools; each says at its top what it does |

## You need

A 64-bit Linux, about 8 GB of free disk space, your own dump of the European cartridge, and:

| What | Version used here | Where |
|---|---|---|
| [wasi-sdk](https://github.com/WebAssembly/wasi-sdk/releases) | 34 | `../tools/wasi-sdk` |
| [WABT](https://github.com/WebAssembly/wabt/releases) | 1.0.42 | `../tools/wabt` |
| Python with `ndspy`, `pefile`, `capstone==5.0.9` | 3.12 | `../tools/venv`, or your own |
| [dsd](https://github.com/AetiasHax/ds-decomp/releases) | 0.11.0 | anywhere |
| `llvm-undname` (Ubuntu: `llvm-18`), CMake, Ninja, GCC | | your system |
| [PSL1GHT](https://github.com/ps3dev/PSL1GHT) and its compilers | ppu-gcc 13.2, spu-gcc 9.5 | `~/ps3dev`, or `PS3DEV` |
| PSL1GHT's source, for its `pkg` tool | dd4e8c9 | `~/ps3dev-src/psl1ght-ref`, or `PSL1GHT_SRC` |
| NVIDIA's `libCg.so`, for the shaders | 3.1 | found by itself in Steam's Linux runtime; otherwise `CGLIB`, the folder it is in |
| SDL2, for the Linux program only | 2.x | your system |

`../tools` lies beside this repository; `PORT_TOOLS` names another place. If `llvm-undname` is not
on the `PATH`, set `PORT_LLVM_UNDNAME` to it.

## The package

From the repository's folder. The first part is needed once; it unpacks your cartridge into
folders that git ignores.

    git submodule update --init --depth 1
    export PATH=$PWD/../tools/venv/bin:$PATH
    ROM=/path/to/your.nds
    python3 decomp/tools/unpack.py "$ROM"
    dsd rom extract --rom "$ROM" --output-path decomp/extracted/dsd
    python3 decomp/tools/asset_catalog.py generate "$ROM" --manifest build/assets/files.tsv \
        --handles build/assets/handles.tsv --nitrofs build/assets \
        --file-header build/generated/NitroFileId.h --handle-header build/generated/AssetHandle.h
    python3 port/tools/ntr_manifest.py

Then the module and the package:

    PORT_WASM_PS3=1 PORT_WASM_PUBLIC=1 port/wasm/build.sh walk_window
    python3 port/wasm/host_ps3/build.py --public "$ROM" --pkg

The result is `build-wasm/ps3-public/packages/SM64DS-PS3-1.0.pkg`. On 20 threads the two take
about five minutes.

`--public` makes a program without the cartridge's data and then checks it
(`debug/romscan.py`): every 24 bytes of the program and of the package are looked for in all of the
cartridge, packed and unpacked. Allowed are names of files and the tables of numbers in
`debug/romscan_known.tsv`, which the decompilation's public source writes out as code. Anything else
stops the build, and so does this machine's user or host name.

**Without `--public` the program holds data of your cartridge.** So does everything in `build-wasm*`,
`build` and `decomp/extracted`. That is for your own console; do not pass it on.

## The first start

`host_ps3/first.c` asks for the language and looks for the `.nds`: in the game's own folder, in
`/dev_hdd0/packages` and on USB sticks. One that is still being sent over the network is waited for.
`host_common/cart.c` does the work:

- The dump stays whole, as `USRDIR/cart.nds`. `host_common/pack.c` reads the game's files out of it.
- It is right when the SHA-256 of its header and its used part is the known one.
- `romdata.recipe.tsv`, which the package brings, says which bytes of the cartridge go where in the
  program's tables. `cart.c` makes `romdata.bin` with it and checks its SHA-256 too.
- A start that was cut off half way is found and done again.

## Linux and tests

    port/wasm/build.sh walk_window                   # the module, with your cartridge's data in it
    python3 port/wasm/host_linux/build.py            # build-wasm/linux/sm64ds-linux

    # the public program instead, as the package has it
    python3 port/wasm/host_linux/build.py --wasm build-wasm-ps3-public/walk_window --out build-wasm/linux-public
    build-wasm/linux-public/sm64ds-linux --root FOLDER

FOLDER is a game folder like the console's: `debug/cart_test.py` tests making one and leaves its
work behind when it is given a third argument, a folder to work in.

- `debug/cart_test.py ROM build/assets`: the first start's work, with bad dumps, full disks and
  power cuts.
- `debug/sweep.py OUT`: every level and every minigame, one after the other, and pictures of them.
- `debug/ps3_run.sh`: one unattended run in RPCS3, with a package or a build's folder.
- `debug/ps3_console.sh`: a real PS3 over the network (webMAN MOD). Read its top first: some of
  webMAN's commands can hang the console.
