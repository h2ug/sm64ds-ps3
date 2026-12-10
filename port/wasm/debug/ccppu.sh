#!/bin/bash
# ccppu.sh [JOBS]: compile the converted game (wasm2c's output of the last Linux build)
# with PSL1GHT's ppu-gcc. Nothing is linked: it shows that the code compiles for the PS3
# and how big it gets. Objects go to build-wasm/ps3try/obj.
set -e
repo=$(cd "$(dirname "$0")/../../.." && pwd); tools=$(dirname "$repo")/tools/wabt
. ~/ps3dev-env.sh
gcc=$(command -v ppu-gcc || command -v powerpc64-ps3-elf-gcc)
w2c=$repo/build-wasm/linux/w2c obj=$repo/build-wasm/ps3try/obj
mkdir -p "$obj"
flags="-std=gnu99 -O2 -mcpu=cell -fno-strict-aliasing -w -ffunction-sections
 -DWABT_BIG_ENDIAN=1 -DWASM_RT_USE_MMAP=0 -DWASM_RT_MEMCHECK_BOUNDS_CHECK=1
 -DWASM_RT_MEMCHECK_GUARD_PAGES=0 -DWASM_RT_NONCONFORMING_UNCHECKED_STACK_EXHAUSTION=1
 -I$w2c -I$tools/include -I$tools/share/wabt/wasm2c"
one() {   # part 0 holds the tables: its TOC is too big for the short form
    extra=; [ "$1" = 0 ] && extra=-mminimal-toc
    $gcc $flags $extra -c "$w2c/sm64_$1.c" -o "$obj/sm64_$1.o" && echo "part $1 ok" || echo "part $1 FAILED"
}
export -f one; export gcc flags w2c obj
ls "$w2c"/sm64_*.c | sed -E 's/.*sm64_([0-9]+)\.c/\1/' | sort -n | nice -n 10 xargs -P "${1:-12}" -I{} bash -c 'one {}'
"${gcc%gcc}size" "$obj"/sm64_*.o | awk 'NR>1{t+=$1;d+=$2;b+=$3} END{printf "code %.1f MB, data %.1f MB, zeroed %.1f MB\n",t/1048576,d/1048576,b/1048576}'
