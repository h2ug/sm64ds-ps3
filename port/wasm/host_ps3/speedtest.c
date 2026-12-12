/* port/wasm/host_ps3/speedtest.c -- the self-running speed test (its packages: build.py --test).
 *
 *   SM64_HOST_SPEEDTEST=TITLE;PART;PART...   PART = NAME,RATE,FROM,TO[,old]
 *       Pictures FROM to TO-1, numbered the way the test aid numbers them (testaid.c), are one part of
 *       the run, and should come RATE a second. "old": in that part the 3D picture goes back to the
 *       main processor every frame, the way it did before the chip kept it, to compare the two.
 *   SM64_HOST_SPEEDTEST_PAGE=SECONDS   the page closes by itself after so long (runs in RPCS3);
 *       unset or 0: it waits for a button.
 *
 * For each part: pictures a second; the processor's work for a picture, which is the time from one
 * picture to the next less the waits for the display and the game's pacing sleeps (so it includes
 * the waits for the graphics chip, and the last millisecond the game spins before its time), on
 * average, at the 95th percentile and the longest; pictures later than a quarter of a period after
 * their time; blocks of sound that had nothing to play.
 *
 * At the end the numbers go to the log, to the first USB stick there is (TITLE.txt, with the log as
 * TITLE.log) and to the screen, a system dialog to photograph. A run that stops early does the same
 * with what it has, and says why. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "host.h"
#include "ps3.h"
#include "testaid.h"

#define PARTS 8
#define BIN 0.25      /* ms */
#define BINS 400      /* 100 ms; the last bin holds everything longer */

typedef struct {
    char name[40];
    unsigned rate, from, to;
    int old;
    unsigned n, late, dry0, dry1;
    double t0, t1, work, work_max, gap_max;
    unsigned hist[BINS];
} Part;

static Part g_part[PARTS];
static int g_parts, g_on = -1;
static char g_title[64];
static double g_last, g_slept_last;

static double now_ms(void) { return (double)host_clock_ns(0) / 1e6; }

int speed_on(void)
{
    if (g_on >= 0) return g_on;
    const char *v = getenv("SM64_HOST_SPEEDTEST");
    g_on = v && *v;
    if (!g_on) return 0;
    char *s = strdup(v), *save = NULL;
    char *t = strtok_r(s, ";", &save);
    snprintf(g_title, sizeof g_title, "%s", t ? t : "SM64DS speed test");
    while ((t = strtok_r(NULL, ";", &save)) && g_parts < PARTS) {
        Part *p = &g_part[g_parts];
        char *c = strchr(t, ','), flag[16] = "";
        if (!c) continue;
        *c = 0;
        if (sscanf(c + 1, "%u,%u,%u,%15s", &p->rate, &p->from, &p->to, flag) < 3 || !p->rate || p->to <= p->from) {
            memset(p, 0, sizeof *p);
            continue;
        }
        snprintf(p->name, sizeof p->name, "%s", t);
        p->old = !strcmp(flag, "old");
        host_log("[speed] part %d: %s, %u a second, pictures %u to %u%s\n", g_parts + 1, p->name, p->rate, p->from,
                 p->to - 1, p->old ? ", the 3D back to the processor" : "");
        ++g_parts;
    }
    free(s);
    return 1;
}

/* rsx_gx.c, gpu_card_ok: the picture that is being made now is in an "old" part */
int speed_old(void)
{
    if (!speed_on()) return 0;
    unsigned pic = aid_shown();
    for (int i = 0; i < g_parts; ++i)
        if (g_part[i].old && pic >= g_part[i].from && pic < g_part[i].to) return 1;
    return 0;
}

/* port_ps3.c: a picture went to the screen after waiting this long for the one before */
void speed_note(double waited)
{
    if (!speed_on()) return;
    double t = now_ms(), slept = host_slept_ms();
    double gap = t - g_last, work = gap - waited - (slept - g_slept_last);
    int first = !g_last;
    g_last = t;
    g_slept_last = slept;
    if (first) return;
    if (work < 0) work = 0;
    unsigned pic = aid_shown();
    for (int i = 0; i < g_parts; ++i) {
        Part *p = &g_part[i];
        if (pic < p->from || pic >= p->to) continue;
        if (!p->n) {
            p->t0 = t;
            p->dry0 = ps3_sound_dry();
            host_log("[speed] part %d (%s) begins\n", i + 1, p->name);
        }
        ++p->n;
        p->t1 = t;
        p->dry1 = ps3_sound_dry();
        p->work += work;
        if (work > p->work_max) p->work_max = work;
        if (gap > p->gap_max) p->gap_max = gap;
        if (gap > 1250.0 / p->rate) ++p->late;
        int b = (int)(work / BIN);
        ++p->hist[b < BINS ? b : BINS - 1];
        if (pic == p->to - 1) host_log("[speed] part %d (%s) ends\n", i + 1, p->name);
    }
}

static double p95(const Part *p)
{
    unsigned want = (p->n * 95 + 99) / 100, have = 0;
    for (int b = 0; b < BINS; ++b)
        if ((have += p->hist[b]) >= want) return (b + 1) * BIN;
    return BINS * BIN;
}

/* the first USB stick that takes the file; -1: none */
static int usb_write(const char *name, const char *data, size_t n, const char *from_file)
{
    for (int u = 0; u < 8; ++u) {
        char path[160];
        snprintf(path, sizeof path, "/dev_usb00%d/%s", u, name);
        int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (f < 0) continue;
        int ok = 1;
        if (data) ok = write(f, data, n) == (ssize_t)n;
        int in = from_file ? open(from_file, O_RDONLY) : -1;
        if (in >= 0) {
            static char buf[65536];
            ssize_t got;
            while (ok && (got = read(in, buf, sizeof buf)) > 0) ok = write(f, buf, (size_t)got) == got;
            close(in);
        }
        fsync(f);
        close(f);
        return ok ? u : -1;
    }
    return -1;
}

/* The end of a speed test, whole or not (why: what stopped it). 0: this is no speed test. */
int speed_end(const char *why)
{
    static int once;
    if (!speed_on() || once++) return 0;
    char page[1100], line[200];
    int n = snprintf(page, sizeof page, "%s\n", g_title);
    if (why) n += snprintf(page + n, sizeof page - n, "STOPPED EARLY: %.90s\n", why);
    n += snprintf(page + n, sizeof page - n, "pictures a second | work ms: mean, 95%%, max | late\n");
    unsigned dry = 0;
    for (int i = 0; i < g_parts && n < (int)sizeof page - 120; ++i) {
        const Part *p = &g_part[i];
        if (p->n < 2) {
            n += snprintf(page + n, sizeof page - n, "%s: not reached\n", p->name);
            continue;
        }
        double secs = (p->t1 - p->t0) / 1000.0;
        n += snprintf(page + n, sizeof page - n, "%s: %.1f of %u | %.1f, %.1f, %.1f | %u\n", p->name,
                      secs > 0 ? (p->n - 1) / secs : 0.0, p->rate, p->work / p->n, p95(p), p->work_max, p->late);
        host_log("[speed] part %d (%s): %u pictures in %.1f s, work %.2f ms on average, 95%% within %.2f, longest %.2f; "
                 "longest from one picture to the next %.2f ms; %u late; %u blocks of sound with nothing to play\n",
                 i + 1, p->name, p->n, secs, p->work / p->n, p95(p), p->work_max, p->gap_max, p->late, p->dry1 - p->dry0);
        dry += p->dry1 - p->dry0;
    }
    n += snprintf(page + n, sizeof page - n, "sound gaps: %u\n", dry);

    /* the title as a file name: letters and digits, one '_' for whatever is between them */
    char file[80];
    int k = 0;
    for (const char *c = g_title; *c && k < 60; ++c) {
        int word = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9');
        if (word) file[k++] = *c;
        else if (k && file[k - 1] != '_') file[k++] = '_';
    }
    while (k && file[k - 1] == '_') --k;
    file[k] = 0;
    host_log("[speed] the page:\n%s", page);
    host_log_sync();
    char log[600];
    snprintf(log, sizeof log, "%s/sm64ds.log", g_ps3_dir);
    snprintf(line, sizeof line, "%s.log", file);
    int usb = usb_write(line, NULL, 0, log);
    snprintf(line, sizeof line, "%s.txt", file);
    if (usb >= 0) usb = usb_write(line, page, (size_t)n, NULL);
    if (usb >= 0) {
        n += snprintf(page + n, sizeof page - n, "USB stick: %s.txt and .log", file);
        host_log("[speed] the page and the log are on /dev_usb00%d\n", usb);
    } else {
        n += snprintf(page + n, sizeof page - n, "no USB stick: the log is in the game's folder");
        host_log("[speed] no USB stick took the files\n");
    }
    /* the dialog takes at most 512 bytes: whole lines up to that (all of it is in the log and on the stick) */
    if (n > 500) {
        page[500] = 0;
        char *cut = strrchr(page, '\n');
        if (cut) *cut = 0;
    }
    const char *s = getenv("SM64_HOST_SPEEDTEST_PAGE");
    ps3_page(page, s ? atof(s) : 0);
    return 1;
}
