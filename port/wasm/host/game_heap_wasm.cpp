/* wasm32 build: where a game translation unit's operator new goes.
 *
 * port/wasm/tools/wcc.py renames the operator new / new[] references of every game
 * object (the files CMake force-includes hal/game_code_seg.h into) to these two, so
 * game allocations reach the game heap exactly as hal/os_arena.cpp's return-address
 * test sends them there on Windows: os_arena_game_alloc is that file's own entry for
 * "a game-side allocation" (the game heap once it exists, the C heap before). */
#include <stddef.h>

extern "C" void *os_arena_game_alloc(size_t size, int array);

extern "C" void *port_wasm_game_new(size_t size) { return os_arena_game_alloc(size, 0); }
extern "C" void *port_wasm_game_new_array(size_t size) { return os_arena_game_alloc(size, 1); }

/* The port spells the DS's global delete as a C function in a few places
   (hal/level_boot.cpp, hal/level_change.cpp); on wasm that name is renamed to this
   (wcc.py's -D_ZdlPv=port_game_ZdlPv) and it is the C++ global operator delete,
   which hal/os_arena.cpp splits by address between the game heap and the C heap. */
extern "C" void port_game_ZdlPv(void *p) { ::operator delete(p); }
