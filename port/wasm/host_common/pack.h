/* port/wasm/host_common/pack.h -- the game's own files (extracted/), all in one file and in memory.
 *
 * The game asks for a file when it first needs it, in the middle of a step: an enemy's walk, one of the
 * player's moves. From the PS3's disk that is 2.5 to 6 ms a file, most of it finding it (measured
 * 2026-12-21: every step of a course that came too late for its picture in between was reading two or
 * three). files.pack in the game's folder holds them all; its list is read at the start, its bytes follow in the
 * background, and wasi.c answers for these names from here.
 *
 * Where the player's own cartridge dump lies in the folder instead (cart.nds, a package for everybody: cart.h), the same bytes
 * are read out of that.
 *
 * mkpack.py makes files.pack. Little endian:
 *   "SM64PACK", then five words: version (1), files, bytes of names, where the data starts, bytes of data
 *   per file three words: its name (from the start of the names), its data (from the start of the data), its size
 *   the names, each with a 0 at its end, in the order of their small letters; then the data */
#ifndef PORT_WASM_PACK_H
#define PORT_WASM_PACK_H

#include <stdint.h>

typedef struct {
    const char *name;
    uint32_t at, size;
} PackFile;

/* files.pack in the folder root, or cart.nds, if there is one */
void pack_start(const char *root);
/* The file of this name (no '/' in front; capitals do not matter), or NULL. */
const PackFile *pack_find(const char *name);
/* 1: a folder that is in the pack with everything it holds, so what pack_find does not know in it is not there */
int pack_is_dir(const char *name);
int pack_covers(const char *name);
/* Its bytes, once they are there. *own: the caller's to free. NULL: they cannot be read. */
const uint8_t *pack_bytes(const PackFile *f, uint8_t **own);
/* somebody writes below one of its folders: from now on the loose files count */
void pack_drop(const char *why);

#endif
