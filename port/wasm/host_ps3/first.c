/* port/wasm/host_ps3/first.c -- see first.h
 *
 * Everything is done here on the main thread: cart.c reports every few milliseconds of its work, and the page is drawn between
 * those. Nothing of the module runs yet. */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sysutil/sysutil.h>
#include <unistd.h>

#include "cart.h"
#include "first.h"
#include "first_pages.h"
#include "host.h"
#include "ps3.h"

extern const char first_settings_json[], first_settings_json_end[];

enum { UP = 0x0001, DOWN = 0x0002, START = 0x0010, CROSS = 0x1000, CIRCLE = 0x2000 };   /* ps3_page_turn's buttons */

static uint32_t *g_page;

/* ------------------------------------------------------------------ settings.json */
static char *settings_text(const char *root, size_t *size)
{
    char path[1024];
    struct stat st;
    snprintf(path, sizeof path, "%s/settings.json", root);
    const int f = open(path, O_RDONLY);
    if (f < 0) return NULL;
    char *t = NULL;
    if (!fstat(f, &st) && st.st_size > 0 && st.st_size < 1 << 20 && (t = calloc(1, (size_t)st.st_size + 1)) &&
        read(f, t, (size_t)st.st_size) != (ssize_t)st.st_size) {
        free(t);
        t = NULL;
    }
    close(f);
    if (t) *size = (size_t)st.st_size;
    return t;
}

/* the one chosen before; NULL: none */
static const char *chosen_language(const char *root)
{
    size_t n;
    char *t = settings_text(root, &n);
    const char *p = t ? strstr(t, "\"Language\"") : NULL, *r = NULL;
    if (p) {
        p += strlen("\"Language\"");
        p += strspn(p, " \t\r\n:");
        for (int i = 0; i < LANGS; ++i)
            if (*p == '"' && !strncmp(p + 1, first_lang[i], 3) && p[4] == '"') r = first_lang[i];
    }
    free(t);
    return r;
}

/* the language goes in as the first setting; what else is there stays. Without a file: the package's own settings. */
static void settings_language(const char *root, int lang)
{
    char path[1024], made[1032], head[64];
    size_t n = 0;
    char *t = settings_text(root, &n);
    if (t && !strchr(t, '{')) {
        free(t);
        t = NULL;
    }
    const char *from = t ? t : first_settings_json;
    if (!t) n = (size_t)(first_settings_json_end - first_settings_json);
    const char *rest = memchr(from, '{', n);
    const size_t left = rest ? n - (size_t)(rest + 1 - from) : 0;
    const char *old = t ? strstr(t, "\"Language\"") : NULL;      /* one that is no language: the first of a name counts */
    snprintf(path, sizeof path, "%s/settings.json", root);
    snprintf(made, sizeof made, "%s.new", path);
    int empty = 1;
    for (size_t i = 0; i < left && empty; ++i) empty = strchr(" \t\r\n}", rest[1 + i]) != NULL;
    const int h = snprintf(head, sizeof head, "{\n  \"Language\": \"%s\"%s", first_lang[lang], empty ? "" : ",");
    const int f = open(made, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    int ok = f >= 0 && rest && write(f, head, (size_t)h) == h && write(f, rest + 1, left) == (ssize_t)left && fsync(f) == 0;
    if (f >= 0) ok = close(f) == 0 && ok;
    if (ok) {
        unlink(path);
        ok = rename(made, path) == 0;
    } else {
        unlink(made);
    }
    host_log("[ps3] first start: language %s%s%s\n", first_lang[lang], ok ? "" : ", but settings.json could not be written", old ? " (another was there)" : "");
    free(t);
}

/* ------------------------------------------------------------------ the pages */
/* one picture; the buttons that were pressed since the last one */
static u32 turn(int changed)
{
    static u32 held = 0xffffffffu;               /* what was held before the first page is no press */
    const u32 now = ps3_page_turn(changed ? g_page : NULL, PAGE_W, PAGE_H), pressed = now & ~held;
    held = now;
    return pressed;
}

static int consoles_language(void)
{
    s32 v = -1;
    sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_LANG, &v);
    return v == SYSUTIL_LANG_SPANISH ? LANG_SPN : v == SYSUTIL_LANG_FRENCH ? LANG_FRN : v == SYSUTIL_LANG_GERMAN ? LANG_GMN : v == SYSUTIL_LANG_ITALIAN ? LANG_ITL : LANG_ENG;
}

static int ask_language(void)
{
    int at = consoles_language(), changed = 1;
    for (;;) {
        if (changed) page_language(at);
        const u32 b = turn(changed);
        if (ps3_closing()) return -1;
        if (b & (CROSS | START)) return at;
        changed = 0;
        if (b & DOWN) changed = 1, at = (at + 1) % LANGS;
        if (b & UP) changed = 1, at = (at + LANGS - 1) % LANGS;
    }
}

/* ------------------------------------------------------------------ the dump */
static struct {
    char path[1024];
    uint64_t size;
    int why;
} g_no[24];                                       /* dumps that will not do: not tried again while they stay as they are */
static int g_nos;

static struct {
    char path[1024];                              /* the one that will do; "" = none */
    int why;                                      /* else: what is wrong with the one that comes nearest */
    char file[256];
} g_found;

static const char *base(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* the reason that says most to the player */
static int weight(int why)
{
    static const signed char w[CART_STOPPED + 1] = {[CART_NOT_NDS] = 1, [CART_OTHER_GAME] = 2, [CART_READ] = 3, [CART_OTHER_REGION] = 4, [CART_SHORT] = 5,
                                                    [CART_CHANGED] = 6, [CART_NO_ROOM] = 7, [CART_WRITE] = 7, [CART_PACKAGE] = 7, [CART_MEMORY] = 7};
    return w[why];
}

static void no_good(const char *path, int why)
{
    if (weight(why) <= weight(g_found.why)) return;
    g_found.why = why;
    snprintf(g_found.file, sizeof g_found.file, "%s", base(path));
}

static void refuse(const char *path, int why)
{
    struct stat st;
    if (g_nos == 24) g_nos = 0;
    snprintf(g_no[g_nos].path, sizeof g_no[0].path, "%s", path);
    g_no[g_nos].size = stat(path, &st) ? 0 : (uint64_t)st.st_size;
    g_no[g_nos++].why = why;
}

static int look_at(const char *path)
{
    CartInfo info;
    int r = cart_look(path, &info);
    for (int i = 0; r == CART_OK && i < g_nos; ++i)
        if (!strcmp(g_no[i].path, path) && g_no[i].size == info.size) r = g_no[i].why;
    if (r != CART_OK) {
        no_good(path, r);
        return 0;
    }
    snprintf(g_found.path, sizeof g_found.path, "%s", path);
    return 1;
}

/* every .nds of a folder and of the folders in it; whatever they are called, their headers say which is the one */
static int look_in(const char *dir, int deeper)
{
    char path[1024];
    struct dirent *e;
    DIR *d = opendir(dir);
    int found = 0, folders = 0;
    if (!d) return 0;
    while (!found && (e = readdir(d))) {
        const size_t n = strlen(e->d_name);
        if (e->d_name[0] == '.' || (size_t)snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= sizeof path) continue;   /* a Mac leaves a "._name.nds" beside each */
        if (n > 4 && !strcasecmp(e->d_name + n - 4, ".nds")) found = look_at(path);
        else if (deeper && ++folders <= 200) found = look_in(path, 0);                  /* no folder: nothing opens */
    }
    closedir(d);
    return found;
}

static int look(const char *root)
{
    static const char *const other[] = {"/dev_sd", "/dev_cf", "/dev_ms"};
    char dev[32];
    memset(&g_found, 0, sizeof g_found);
    if (look_in(root, 0)) return 1;
    for (int i = 0; i < 8; ++i) {
        snprintf(dev, sizeof dev, "/dev_usb%03d", i);
        if (look_in(dev, 1)) return 1;
    }
    for (size_t i = 0; i < sizeof other / sizeof other[0]; ++i)
        if (look_in(other[i], 1)) return 1;
    return 0;
}

static int on_work(CartWork *w)
{
    turn(page_copy_bar(w->done, w->total));
    return ps3_closing();
}

/* the folder gets what is missing in it; 0: the player leaves */
static int get_ready(const char *root, int lang)
{
    int was = -1, wait = 0;
    char file[256] = "";
    for (;;) {
        if (wait-- <= 0) {
            const int found = look(root);
            if (found) {
                const int here = !strncmp(g_found.path, root, strlen(root)) && g_found.path[strlen(root)] == '/';
                CartWork work = {.step = on_work};
                char from[1024];
                snprintf(from, sizeof from, "%s", g_found.path);
                host_log("[ps3] first start: %s\n", from);
                page_copy(lang, here);
                turn(1);
                const uint64_t t = host_clock_ns(0);
                const int r = cart_install(from, root, &work);
                host_log("[ps3] first start: %s, %.1f s\n", cart_said(r), (double)(host_clock_ns(0) - t) / 1e9);
                if (r == CART_STOPPED || ps3_closing()) return 0;
                if (r == CART_OK && here) return 1;
                if (r == CART_OK) {
                    page_done(lang);
                    for (int changed = 1;; changed = 0) {
                        if (turn(changed) & (CROSS | START)) return 1;
                        if (ps3_closing()) return 0;
                    }
                }
                /* a stick that was pulled out may come back as it was */
                if (r != CART_READ) refuse(from, r);
                no_good(from, r);
            }
            /* what went wrong with a stick that is out now stays on the page */
            const int gone = !g_found.why && was == CART_READ;
            if (!gone && (g_found.why != was || strcmp(file, g_found.file))) {
                was = g_found.why;
                snprintf(file, sizeof file, "%s", g_found.file);
                if (was) host_log("[ps3] first start: %s: %s\n", file, cart_said(was));
                page_need(lang, was, file);
                turn(1);
            } else if (found) {
                page_need(lang, was, file);          /* the copying's page was up */
                turn(1);
            }
            wait = 60;
        }
        if (turn(0) & CIRCLE) return 0;
        if (ps3_closing()) return 0;
    }
}

int first_start(const char *root)
{
    const char *has = chosen_language(root);
    const int ready = cart_ready(root);
    int lang = 0, go = 1;
    if (has && ready) return 1;
    ps3_video_open();
    if (!(g_page = pages_open())) host_fatal("no memory for the first start's pages");
    host_log("[ps3] first start: %s, %s\n", has ? has : "no language yet", ready ? "the game's data is there" : "no game data yet");
    for (int i = 0; has && i < LANGS; ++i)
        if (has == first_lang[i]) lang = i;
    if (!has) {
        lang = ask_language();
        go = lang >= 0;
        if (go) settings_language(root, lang);
    }
    if (go && !ready) go = get_ready(root, lang);
    pages_close();
    g_page = NULL;
    if (!go) host_log("[ps3] first start: the player leaves\n");
    return go;
}
