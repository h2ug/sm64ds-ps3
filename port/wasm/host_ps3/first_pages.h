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
/* What is needed, and what was wrong with the last dump that was found: one of cart.h's results and its file's name (reason 0:
   none was found yet) */
void page_need(int lang, int reason, const char *file);
void page_copy(int lang, int update);            /* update: only the tables are made again, no stick has to stay in */
int page_copy_bar(uint32_t done, uint32_t total);   /* on that page; 0: it looks as before */
void page_done(int lang);
/* how far to the right and down the last page's letters went, for the check */
extern int page_right, page_bottom;

#endif
