/* port/wasm/host_ps3/first_pages.h -- the pages of a first start (first.c), drawn into a picture of PAGE_W x PAGE_H.
 * Nothing in here belongs to the console: debug/first_pages.py looks at all of them on this machine. */
#ifndef PORT_WASM_FIRST_PAGES_H
#define PORT_WASM_FIRST_PAGES_H

#include <stdint.h>

enum { PAGE_W = 1280, PAGE_H = 720 };
enum { LANG_ENG, LANG_FRN, LANG_GMN, LANG_ITL, LANG_SPN, LANGS };   /* the cartridge's five, in its firmware's order */

extern const char *const first_lang[LANGS];      /* "eng", ...: what SM64DS_LANGUAGE takes */

/* 0xffRRGGBB; NULL: no memory. The pages below change it. */
uint32_t *pages_open(void);
void pages_close(void);

void page_language(int marked);
/* What is needed, and what was wrong with the last dump that was found: one of cart.h's results, its file's name, and whether
   it is on a stick (reason 0: none was found yet). percent: how much is there of a file that is being copied to the console right now; -1: none. */
void page_need(int lang, int reason, const char *file, int stick, int percent);
enum { COPY_STICK, COPY_DISK, COPY_AGAIN };      /* from a stick, which has to stay in; from the console's disk; only the tables are made again */
void page_copy(int lang, int how);
int page_copy_bar(uint32_t done, uint32_t total);   /* on that page; 0: it looks as before */
void page_done(int lang, int stick);
/* how far to the right and down the last page's letters went, for the check */
extern int page_right, page_bottom;

#endif
