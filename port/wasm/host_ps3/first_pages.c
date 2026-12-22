/* port/wasm/host_ps3/first_pages.c -- see first_pages.h */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cart.h"
#include "first_font.h"
#include "first_pages.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_GIF
#define STBI_NO_STDIO
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_image.h"
#pragma GCC diagnostic pop

extern const uint8_t first_font_png[], first_font_png_end[], first_icon_png[], first_icon_png_end[];

const char *const first_lang[LANGS] = {"eng", "frn", "gmn", "itl", "spn"};

/* ------------------------------------------------------------------ what the pages say */
#define CROSS "\xee\x80\x80"
#define CIRCLE "\xee\x80\x81"
enum { T_NAME, T_PICK, T_NEED, T_NEED_WHY, T_WAY_1, T_WAY_2, T_LOOKING, T_COMING, T_PULLED, T_QUIT, T_COPY, T_COPY_1, T_COPY_2, T_COPY_3, T_DONE, T_DONE_1, T_DONE_2, T_PLAY, TEXTS };
/* the folder a package sent over the network goes to as well (first.c looks there) */
#define FOLDER "/dev_hdd0/packages"
static const char *const g_say[LANGS][TEXTS] = {
    [LANG_ENG] = {"English", CROSS " Select", "Your copy of the game is needed",
                  "This program does not include the game. It reads it from the .nds file of your own Super Mario 64 DS cartridge, European version.",
                  "With webMAN MOD, copy the .nds file to", "Or copy it to a USB stick (FAT32) and plug it in",
                  "Looking for the .nds file…", "The .nds file is arriving… %d %%", "Was the USB stick removed?",
                  CIRCLE " Quit", "Preparing the game", "This happens only once.", "Do not remove the USB stick or turn off the console.",
                  "Do not turn off the console.", "All done!", "You can remove the USB stick now.", "The game has its own copy now. You can delete the other one.", CROSS " Play"},
    [LANG_FRN] = {"Français", CROSS " Choisir", "Il manque ta copie du jeu",
                  "Ce programme ne contient pas le jeu : il le lit dans le fichier .nds de ta propre cartouche de Super Mario 64 DS, version européenne.",
                  "Avec webMAN MOD, copie le fichier .nds dans", "Ou copie-le sur une clé USB (FAT32) et branche-la",
                  "Recherche du fichier .nds…", "Le fichier .nds arrive… %d %%", "La clé USB a-t-elle été retirée ?",
                  CIRCLE " Quitter", "Préparation du jeu", "Cela n’arrive qu’une fois.", "Ne retire pas la clé USB et n’éteins pas la console.",
                  "N’éteins pas la console.", "C’est prêt !", "Tu peux retirer la clé USB.", "Le jeu a maintenant sa propre copie. Tu peux effacer l’autre.", CROSS " Jouer"},
    [LANG_GMN] = {"Deutsch", CROSS " Auswählen", "Deine Kopie des Spiels fehlt",
                  "Dieses Programm enthält das Spiel nicht. Es liest es aus der .nds-Datei deines eigenen Moduls von Super Mario 64 DS, europäische Version.",
                  "Kopiere die .nds-Datei mit webMAN MOD nach", "Oder auf einen USB-Stick (FAT32), und stecke ihn ein",
                  "Suche nach der .nds-Datei…", "Die .nds-Datei kommt an… %d %%", "Wurde der USB-Stick entfernt?",
                  CIRCLE " Beenden", "Das Spiel wird vorbereitet", "Das geschieht nur einmal.", "Entferne den USB-Stick nicht und schalte die Konsole nicht aus.",
                  "Schalte die Konsole nicht aus.", "Fertig!", "Du kannst den USB-Stick jetzt entfernen.", "Das Spiel hat jetzt seine eigene Kopie. Die andere kannst du löschen.", CROSS " Spielen"},
    [LANG_ITL] = {"Italiano", CROSS " Scegli", "Serve la tua copia del gioco",
                  "Questo programma non contiene il gioco: lo legge dal file .nds della tua cartuccia di Super Mario 64 DS, versione europea.",
                  "Con webMAN MOD, copia il file .nds in", "Oppure copialo su una chiavetta USB (FAT32) e collegala",
                  "Ricerca del file .nds…", "Il file .nds sta arrivando… %d %%", "La chiavetta USB è stata tolta?",
                  CIRCLE " Esci", "Preparazione del gioco", "Succede solo questa volta.", "Non togliere la chiavetta USB e non spegnere la console.",
                  "Non spegnere la console.", "Tutto pronto!", "Ora puoi togliere la chiavetta USB.", "Ora il gioco ha la sua copia. Puoi cancellare l’altra.", CROSS " Gioca"},
    [LANG_SPN] = {"Español", CROSS " Elegir", "Falta tu copia del juego",
                  "Este programa no trae el juego: lo lee del archivo .nds de tu propio cartucho de Super Mario 64 DS, versión europea.",
                  "Con webMAN MOD, copia el archivo .nds a", "O cópialo a una memoria USB (FAT32) y conéctala",
                  "Buscando el archivo .nds…", "Está llegando el archivo .nds… %d %%", "¿Se quitó la memoria USB?",
                  CIRCLE " Salir", "Preparando el juego", "Solo se hace esta vez.", "No quites la memoria USB ni apagues la consola.",
                  "No apagues la consola.", "¡Listo!", "Ya puedes quitar la memoria USB.", "El juego ya tiene su propia copia. Puedes borrar la otra.", CROSS " Jugar"},
};

/* by cart.h's results; %s is the file's name */
static const char *const g_wrong[LANGS][CART_STOPPED] = {
    [LANG_ENG] = {[CART_READ] = "%s could not be read.",
                  [CART_NOT_NDS] = "%s is not a Nintendo DS cartridge.",
                  [CART_OTHER_GAME] = "%s is another game.",
                  [CART_OTHER_REGION] = "%s is the right game, but from another region. The European version is needed.",
                  [CART_SHORT] = "%s is incomplete: its end is missing.",
                  [CART_CHANGED] = "%s is not the same as the original cartridge: it was modified or it is damaged.",
                  [CART_NO_ROOM] = "The PS3’s disk is full. Free at least 30 MB.",
                  [CART_WRITE] = "The PS3 could not save the data on its disk.",
                  [CART_PACKAGE] = "The installation is incomplete. Install the package again.",
                  [CART_MEMORY] = "There is not enough memory. Quit and start again."},
    [LANG_FRN] = {[CART_READ] = "Impossible de lire %s.",
                  [CART_NOT_NDS] = "%s n’est pas une cartouche de Nintendo DS.",
                  [CART_OTHER_GAME] = "%s est un autre jeu.",
                  [CART_OTHER_REGION] = "%s est le bon jeu, mais d’une autre région. Il faut la version européenne.",
                  [CART_SHORT] = "%s est incomplet : il manque la fin.",
                  [CART_CHANGED] = "%s n’est pas identique à la cartouche d’origine : il est modifié ou abîmé.",
                  [CART_NO_ROOM] = "Le disque de la PS3 est plein. Libère au moins 30 Mo.",
                  [CART_WRITE] = "La PS3 n’a pas pu enregistrer les données sur son disque.",
                  [CART_PACKAGE] = "L’installation est incomplète. Installe à nouveau le paquet.",
                  [CART_MEMORY] = "Il n’y a pas assez de mémoire. Quitte et relance le jeu."},
    [LANG_GMN] = {[CART_READ] = "%s konnte nicht gelesen werden.",
                  [CART_NOT_NDS] = "%s ist kein Nintendo-DS-Modul.",
                  [CART_OTHER_GAME] = "%s ist ein anderes Spiel.",
                  [CART_OTHER_REGION] = "%s ist das richtige Spiel, aber aus einer anderen Region. Nötig ist die europäische Version.",
                  [CART_SHORT] = "%s ist unvollständig: Das Ende fehlt.",
                  [CART_CHANGED] = "%s stimmt nicht mit dem Original überein: Die Datei wurde verändert oder ist beschädigt.",
                  [CART_NO_ROOM] = "Die Festplatte der PS3 ist voll. Schaffe mindestens 30 MB Platz.",
                  [CART_WRITE] = "Die PS3 konnte die Daten nicht auf ihrer Festplatte speichern.",
                  [CART_PACKAGE] = "Die Installation ist unvollständig. Installiere das Paket noch einmal.",
                  [CART_MEMORY] = "Der Speicher reicht nicht aus. Beende das Spiel und starte es neu."},
    [LANG_ITL] = {[CART_READ] = "Impossibile leggere %s.",
                  [CART_NOT_NDS] = "%s non è una cartuccia per Nintendo DS.",
                  [CART_OTHER_GAME] = "%s è un altro gioco.",
                  [CART_OTHER_REGION] = "%s è il gioco giusto, ma di un’altra regione. Serve la versione europea.",
                  [CART_SHORT] = "%s è incompleto: manca la parte finale.",
                  [CART_CHANGED] = "%s non è uguale alla cartuccia originale: è modificato o danneggiato.",
                  [CART_NO_ROOM] = "Il disco della PS3 è pieno. Libera almeno 30 MB.",
                  [CART_WRITE] = "La PS3 non è riuscita a salvare i dati sul disco.",
                  [CART_PACKAGE] = "L’installazione è incompleta. Installa di nuovo il pacchetto.",
                  [CART_MEMORY] = "La memoria non basta. Esci e riavvia il gioco."},
    [LANG_SPN] = {[CART_READ] = "No se pudo leer %s.",
                  [CART_NOT_NDS] = "%s no es un cartucho de Nintendo DS.",
                  [CART_OTHER_GAME] = "%s es otro juego.",
                  [CART_OTHER_REGION] = "%s es el juego correcto, pero de otra región. Hace falta la versión europea.",
                  [CART_SHORT] = "%s está incompleto: le falta el final.",
                  [CART_CHANGED] = "%s no es igual al cartucho original: está modificado o dañado.",
                  [CART_NO_ROOM] = "El disco de la PS3 está lleno. Libera al menos 30 MB.",
                  [CART_WRITE] = "La PS3 no pudo guardar los datos en su disco.",
                  [CART_PACKAGE] = "La instalación está incompleta. Instala el paquete otra vez.",
                  [CART_MEMORY] = "No hay memoria suficiente. Cierra el juego y ábrelo otra vez."},
};

/* ------------------------------------------------------------------ drawing */
enum { WHITE = 0xffffff, SOFT = 0xc7dcff, GOLD = 0xffd25a, INK = 0x3a2200 };
static uint32_t *g_px, *g_back;
static uint8_t *g_font, *g_icon;
static int g_fw, g_iw, g_ih;
static struct { uint8_t from, to; } g_ink[FONT_GLYPHS];        /* the columns of a letter's cell that hold anything */
int page_right, page_bottom;

static void dot(int x, int y, uint32_t rgb, uint32_t a)        /* a: 0..256 */
{
    if ((unsigned)x >= PAGE_W || (unsigned)y >= PAGE_H) return;
    uint32_t *p = &g_px[y * PAGE_W + x];
    const uint32_t b = 256 - a, rb = ((rgb & 0xff00ff) * a + (*p & 0xff00ff) * b) >> 8, g = ((rgb & 0xff00) * a + (*p & 0xff00) * b) >> 8;
    *p = 0xff000000u | (rb & 0xff00ff) | (g & 0xff00);
}

/* a box with round corners; line > 0: only its rim, so wide */
static void box(int x, int y, int w, int h, float r, float line, uint32_t rgb, float alpha)
{
    const float hw = w * .5f, hh = h * .5f;
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i) {
            const float dx = fabsf(i + .5f - hw) - (hw - r), dy = fabsf(j + .5f - hh) - (hh - r);
            float d = dx > 0 && dy > 0 ? sqrtf(dx * dx + dy * dy) - r : (dx > dy ? dx : dy) - r;
            float c = .5f - d;
            if (line > 0 && .5f + d + line < c) c = .5f + d + line;
            if (c > 0) dot(x + i, y + j, rgb, (uint32_t)((c > 1 ? 1 : c) * alpha * 256));
        }
}

static uint32_t utf8(const char **s)
{
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++, more = c < 0x80 ? 0 : c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
    if (c >= 0x80) c = more ? c & (0x3f >> more) : 0xfffd;
    for (; more && (*p & 0xc0) == 0x80; --more) c = c << 6 | (*p++ & 0x3f);
    *s = (const char *)p;
    return c;
}

static int letter(uint32_t c)
{
    int q = 0;
    for (int i = 0; i < FONT_GLYPHS; ++i) {
        if (g_letter[i].code == c) return i;
        if (g_letter[i].code == '?') q = i;
    }
    return q;
}

static float text_wide(const char *s, const char *end, float size)
{
    float w = 0;
    while (s < end) w += g_letter[letter(utf8(&s))].wide * .5f * size / FONT_EM;
    return w;
}

static void text_draw(float x, int y, float size, uint32_t rgb, const char *s, const char *end)
{
    const float k = size / FONT_EM, back = 1 / k;
    y -= (int)(FONT_TOP * k);
    while (s < end) {
        const int g = letter(utf8(&s));
        const uint8_t *cell = g_font + g / FONT_COLS * FONT_CH * g_fw + g % FONT_COLS * FONT_CW;
        const float ox = x - FONT_LEFT * k;
        if (g_ink[g].to > g_ink[g].from)
            for (int py = 0; py < (int)(FONT_CH * k) + 1; ++py)
                for (int px = (int)floorf(ox + g_ink[g].from * k); px <= (int)(ox + g_ink[g].to * k); ++px) {
                    uint32_t sum = 0;
                    for (int v = 0; v < 3; ++v)                 /* nine points of the letter to one of the page */
                        for (int u = 0; u < 3; ++u) {
                            const int cx = (int)floorf((px + (u + .5f) / 3 - ox) * back), cy = (int)((py + (v + .5f) / 3) * back);
                            if ((unsigned)cx < FONT_CW && cy < FONT_CH) sum += cell[cy * g_fw + cx];
                        }
                    if (!sum) continue;
                    dot(px, y + py, rgb, sum * 256 / (9 * 255));
                    if (px > page_right) page_right = px;
                    if (y + py > page_bottom) page_bottom = y + py;
                }
        x += g_letter[g].wide * .5f * k;
    }
}

/* text in lines no wider than w; centred if mid. Returns how high it came to be. draw 0: only that. */
static int text(int x, int y, int w, float size, uint32_t rgb, int mid, int draw, const char *s)
{
    const int step = (int)(size * 1.32f);
    int h = 0;
    while (*s) {
        const char *end = s, *p = s;
        for (;;) {                                               /* word by word */
            while (*p && *p != ' ') ++p;
            if (end != s && text_wide(s, p, size) > w) break;
            end = p;
            if (!*p) break;
            ++p;
        }
        if (draw) text_draw(mid ? x + (w - text_wide(s, end, size)) * .5f : (float)x, y + h, size, rgb, s, end);
        h += step;
        for (s = end; *s == ' '; ++s) {}
    }
    return h;
}

static void icon(int x, int y, int w)
{
    const int h = w * g_ih / g_iw;
    const float k = (float)g_iw / w;
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i) {
            float fx = (i + .5f) * k - .5f, fy = (j + .5f) * k - .5f, c[4] = {0, 0, 0, 0};
            if (fx < 0) fx = 0;
            if (fy < 0) fy = 0;
            const int ix = (int)fx, iy = (int)fy;
            for (int v = 0; v < 2; ++v)
                for (int u = 0; u < 2; ++u) {
                    const uint8_t *p = g_icon + 4 * ((iy + v < g_ih ? iy + v : g_ih - 1) * g_iw + (ix + u < g_iw ? ix + u : g_iw - 1));
                    const float q = (u ? fx - ix : 1 - (fx - ix)) * (v ? fy - iy : 1 - (fy - iy)) * p[3];
                    for (int n = 0; n < 3; ++n) c[n] += q * p[n];
                    c[3] += q;
                }
            if (c[3] > 0)
                dot(x + i, y + j, (uint32_t)(c[0] / c[3]) << 16 | (uint32_t)(c[1] / c[3]) << 8 | (uint32_t)(c[2] / c[3]), (uint32_t)(c[3] * 256 / 255));
        }
}

/* the sky of the icon, darker, with the same rings on it, in a golden frame */
static void background(void)
{
    static const float top[3] = {27, 61, 166}, low[3] = {10, 22, 74};
    for (int y = 0; y < PAGE_H; ++y)
        for (int x = 0; x < PAGE_W; ++x) {
            const float t = (float)y / PAGE_H, dx = x - PAGE_W * .5f, dy = (y - 160) * 1.1f, r = sqrtf(dx * dx + dy * dy);
            const float in = r < 150 ? 0 : r > 230 ? 1 : (r - 150) / 80, wave = in > 0 ? in * cosf((r - 170) * .105f) * expf(-(r - 150) / 330) * 15 : 0;
            uint32_t c = 0xff;
            for (int n = 0; n < 3; ++n) {
                /* a grain finer than a step, or the slow change shows as stripes */
                float v = top[n] + (low[n] - top[n]) * t + wave + (((x * 7 + y * 13 + n * 5) & 15) - 7.5f) / 16;
                c = c << 8 | (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
            g_back[y * PAGE_W + x] = c;
        }
    uint32_t *const px = g_px;
    g_px = g_back;
    box(22, 18, PAGE_W - 44, PAGE_H - 36, 20, 3, GOLD, .75f);
    g_px = px;
}

static void fresh(void)
{
    memcpy(g_px, g_back, PAGE_W * PAGE_H * 4);
    page_right = page_bottom = 0;
}

uint32_t *pages_open(void)
{
    int w, h, n;
    g_font = stbi_load_from_memory(first_font_png, (int)(first_font_png_end - first_font_png), &g_fw, &h, &n, 1);
    g_icon = stbi_load_from_memory(first_icon_png, (int)(first_icon_png_end - first_icon_png), &w, &g_ih, &n, 4);
    g_iw = w;
    g_px = malloc(PAGE_W * PAGE_H * 4);
    g_back = malloc(PAGE_W * PAGE_H * 4);
    if (!g_font || !g_icon || !g_px || !g_back || g_fw != FONT_COLS * FONT_CW || h * FONT_COLS < FONT_GLYPHS * FONT_CH) {
        pages_close();
        return NULL;
    }
    for (int i = 0; i < FONT_GLYPHS; ++i) {
        const uint8_t *cell = g_font + i / FONT_COLS * FONT_CH * g_fw + i % FONT_COLS * FONT_CW;
        g_ink[i].from = FONT_CW;
        for (int y = 0; y < FONT_CH; ++y)
            for (int x = 0; x < FONT_CW; ++x)
                if (cell[y * g_fw + x]) {
                    if (x < g_ink[i].from) g_ink[i].from = (uint8_t)x;
                    if (x + 1 > g_ink[i].to) g_ink[i].to = (uint8_t)(x + 1);
                }
    }
    background();
    fresh();
    return g_px;
}

void pages_close(void)
{
    free(g_font);
    free(g_icon);
    free(g_px);
    free(g_back);
    g_font = g_icon = NULL;
    g_px = g_back = NULL;
}

/* ------------------------------------------------------------------ the pages */
static void hint(int right, const char *s)       /* at the bottom, to the right or in the middle */
{
    const int w = (int)text_wide(s, s + strlen(s), 30) + 1;
    text(right ? PAGE_W - 90 - w : 0, 630, right ? w + 40 : PAGE_W, 30, GOLD, !right, 1, s);
}

void page_language(int marked)
{
    fresh();
    icon(PAGE_W / 2 - 180, 48, 360);
    for (int i = 0; i < LANGS; ++i) {
        const int y = 280 + i * 66;
        if (i == marked) box(PAGE_W / 2 - 200, y, 400, 60, 22, 0, GOLD, 1);
        text(0, y + 3, PAGE_W, 40, i == marked ? INK : WHITE, 1, 1, g_say[i][T_NAME]);
    }
    hint(0, g_say[marked][T_PICK]);
}

void page_need(int lang, int reason, const char *file, int stick, int percent)
{
    static const char *const way[2] = {"FTP", "USB"};
    char what[700], name[120], line[160];
    const char *const *t = g_say[lang];
    int y = 74;
    fresh();
    icon(PAGE_W - 90 - 270, 66, 270);
    y += text(90, y, 800, 46, GOLD, 0, 1, t[T_NEED]) + 14;
    y += text(90, y, 780, 28, WHITE, 0, 1, t[T_NEED_WHY]) + 18;
    if (y < 290) y = 290;
    for (int i = 0; i < 2; ++i) {
        box(90, y, 92, 50, 25, 0, GOLD, 1);
        text(90, y + 6, 92, 28, INK, 1, 1, way[i]);
        y += text(204, y + 4, PAGE_W - 204 - 80, 30, WHITE, 0, 1, t[T_WAY_1 + i]);
        if (!i) y += text(204, y + 4, PAGE_W - 204 - 80, 30, GOLD, 0, 1, FOLDER);
        y += 24;
    }
    if (reason > CART_OK && reason < CART_STOPPED && g_wrong[lang][reason]) {
        /* a long file name keeps its beginning and its end */
        const size_t n = strlen(file ? file : "");
        const char *p = file ? file : "";
        if (text_wide(p, p + n, 28) > 420) {
            size_t a = 0, b = n;
            while (a < n && a < 60 && text_wide(p, p + a, 28) < 200) do ++a; while ((p[a] & 0xc0) == 0x80);
            while (b > a && n - b < 50 && text_wide(p + b, p + n, 28) < 200) do --b; while ((p[b] & 0xc0) == 0x80);
            snprintf(name, sizeof name, "«%.*s…%s»", (int)a, p, p + b);
        } else {
            snprintf(name, sizeof name, "«%.110s»", p);
        }
        const int k = snprintf(what, sizeof what, g_wrong[lang][reason], name);
        if (reason == CART_READ && stick) snprintf(what + k, sizeof what - (size_t)k, " %s", t[T_PULLED]);
        const int h = text(0, 0, PAGE_W - 180 - 60, 28, 0, 0, 0, what);
        y = 604 - (h + 32);
        box(90, y, PAGE_W - 180, h + 32, 20, 0, 0x7a1626, .92f);
        box(90, y, PAGE_W - 180, h + 32, 20, 2.5f, 0xff9a7a, 1);
        text(120, y + 14, PAGE_W - 180 - 60, 28, WHITE, 0, 1, what);
    }
    snprintf(line, sizeof line, t[percent < 0 ? T_LOOKING : T_COMING], percent);
    text(90, 630, 800, 28, SOFT, 0, 1, line);
    hint(1, t[T_QUIT]);
}

enum { BAR_X = 240, BAR_Y = 520, BAR_W = PAGE_W - 480, BAR_H = 40 };
static int g_bar;

void page_copy(int lang, int how)
{
    const char *const *t = g_say[lang];
    fresh();
    icon(PAGE_W / 2 - 200, 56, 400);
    text(60, 312, PAGE_W - 120, 50, GOLD, 1, 1, t[T_COPY]);
    int y = 392;
    if (how != COPY_AGAIN) y += text(80, y, PAGE_W - 160, 30, WHITE, 1, 1, t[T_COPY_1]) + 6;
    text(80, y, PAGE_W - 160, 30, WHITE, 1, 1, t[how == COPY_STICK ? T_COPY_2 : T_COPY_3]);
    g_bar = -1;
    page_copy_bar(0, 1);
}

int page_copy_bar(uint32_t done, uint32_t total)
{
    const int n = total ? (int)((uint64_t)done * (BAR_W - 12) / total) : 0;
    char s[8];
    if (n == g_bar) return 0;
    g_bar = n;
    for (int y = BAR_Y - 2; y < BAR_Y + BAR_H + 70; ++y) memcpy(g_px + y * PAGE_W + BAR_X - 4, g_back + y * PAGE_W + BAR_X - 4, (BAR_W + 8) * 4);
    box(BAR_X, BAR_Y, BAR_W, BAR_H, BAR_H / 2, 0, 0x071338, .85f);
    if (n > 0) box(BAR_X + 6, BAR_Y + 6, n < BAR_H - 12 ? BAR_H - 12 : n, BAR_H - 12, (BAR_H - 12) / 2.f, 0, GOLD, 1);
    box(BAR_X, BAR_Y, BAR_W, BAR_H, BAR_H / 2, 2.5f, SOFT, .9f);
    snprintf(s, sizeof s, "%d %%", total ? (int)((uint64_t)done * 100 / total) : 0);
    text(BAR_X, BAR_Y + BAR_H + 12, BAR_W, 30, WHITE, 1, 1, s);
    return 1;
}

void page_done(int lang, int stick)
{
    const char *const *t = g_say[lang];
    fresh();
    icon(PAGE_W / 2 - 240, 70, 480);
    text(60, 370, PAGE_W - 120, 64, GOLD, 1, 1, t[T_DONE]);
    text(80, 474, PAGE_W - 160, 32, WHITE, 1, 1, t[stick ? T_DONE_1 : T_DONE_2]);
    hint(0, t[T_PLAY]);
}
