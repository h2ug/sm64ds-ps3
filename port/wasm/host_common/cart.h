/* port/wasm/host_common/cart.h -- the player's own cartridge dump (.nds).
 *
 * A package for everybody holds nothing of the game: all of it comes from the dump the player brings. The dump stays whole.
 * cart_install copies it into the game's folder as cart.nds, and pack.c answers for the game's files straight out of that.
 * What the port wants besides is made once and kept in build/assets: lists of the files, and romdata.bin, the program's own
 * tables, put together from pieces of the cartridge's program. Which pieces says romdata.recipe.tsv, which comes with the
 * package and holds places, lengths and one check sum, the whole's. These files are the ones port/tools/portable_kit/extract_assets.py
 * makes on a PC, byte for byte, but for romdata.manifest: only its first line, all the game reads (debug/cart_test.py compares them).
 *
 * No screen and no pad in here: the PS3's side of a first start is host_ps3/first.c. */
#ifndef PORT_WASM_CART_H
#define PORT_WASM_CART_H

#include <stdint.h>

#define CART_NAME "cart.nds"

enum {
    CART_OK,
    CART_READ,           /* it cannot be read (any more) */
    CART_NOT_NDS,        /* no DS cartridge */
    CART_OTHER_GAME,
    CART_OTHER_REGION,   /* the game, but not the European one: this program was made from that */
    CART_SHORT,          /* the file ends before the cartridge does */
    CART_CHANGED,        /* its contents are not the shop's cartridge's: changed, or a faulty copy */
    CART_NO_ROOM,
    CART_WRITE,
    CART_PACKAGE,        /* the package's own list is missing or damaged */
    CART_MEMORY,
    CART_STOPPED         /* work->step said so */
};

typedef struct {
    char code[5];        /* the game code, "ASMP" */
    uint32_t used;       /* bytes the cartridge fills */
    uint64_t size;       /* bytes the file has */
} CartInfo;

/* where cart_install is. It calls step, if there is one, every few milliseconds of work: to show it, and to stop it (not 0). */
typedef struct CartWork {
    uint32_t done, total;            /* bytes, roughly as long as they take */
    int (*step)(struct CartWork *work);
} CartWork;

/* 1: root holds the cartridge and the tables this package wants */
int cart_ready(const char *root);
/* the first look at a file: its header and its length */
int cart_look(const char *path, CartInfo *info);
/* from: a dump, which may lie in root already (then it is renamed, not copied). A failure or a power cut on the way leaves
   nothing that cart_ready takes for good. */
int cart_install(const char *from, const char *root, CartWork *work);
/* what went wrong, for the log */
const char *cart_said(int result);

/* The named files of a cartridge, in the order of their numbers, out of its two tables. Free file and names. */
typedef struct {
    uint32_t id, name, at, size;     /* name: from the start of names */
} CartFile;
typedef struct {
    CartFile *file;
    char *names;                     /* each with a 0 at its end */
    uint32_t files, names_size;
} CartList;
int cart_list(const uint8_t *fnt, uint32_t fnt_size, const uint8_t *fat, uint32_t fat_size, uint32_t used, CartList *out);

#endif
