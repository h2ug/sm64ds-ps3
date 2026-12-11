/* port/wasm/host_linux/port_sdl.c -- the "port" imports of port_host.h on SDL2.
 *
 * One window with a renderer; present() streams the module's BGRX picture into a
 * texture. Events go back to the module in Win32 terms (WM_*, VK_*). The first game
 * controller is the pad, in XInput's layout (analog sticks, +y up). Sound is SDL's
 * queue: the module writes 16-bit PCM and asks how much has played. */
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "port_sdl.h"
#include "testaid.h"

typedef struct w2c_port P;

static int g_sdl_up;
static SDL_Window *g_win;
static SDL_Renderer *g_ren;
static SDL_Texture *g_tex;
static int g_tw, g_th;
static int g_vsync;
static SDL_GameController *g_pad;
static SDL_JoystickID g_pad_id = -1;
static SDL_AudioDeviceID g_audio;
static uint64_t g_audio_written;
static int g_audio_virtual;             /* SM64_HOST_TURBO: a device that follows the module's clock */
static uint64_t g_audio_bps, g_audio_done, g_audio_at;
static FILE *g_wav;                     /* SM64_HOST_WAV=FILE: everything the module plays */
static uint32_t g_wav_bytes;
static int g_close_requests;

/* What the display does with the pictures, one line a minute and one at the end: with
   vsync on, the hand-over waits while the picture before it still waits for its refresh. */
static struct {
    uint32_t n, waits, swap_n;
    double waited, longest, swap_sum, t0;
} g_out;

static double out_ms(void)
{
    return (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

static void out_report(double now)
{
    if (g_out.n < 2 || now <= g_out.t0) return;
    fprintf(stderr, "[host] screen: %u pictures in %.1f s = %.2f a second, vsync %s; %u waited for the display (%.2f ms on average, %.2f the longest)\n",
            g_out.n, (now - g_out.t0) / 1000.0, g_out.n * 1000.0 / (now - g_out.t0), g_vsync ? "on" : "off",
            g_out.waits, g_out.waits ? g_out.waited / g_out.waits : 0.0, g_out.longest);
    memset(&g_out, 0, sizeof g_out);
    g_out.t0 = now;
}

/* the swap's own time; more than half a millisecond of it is the display's */
static uint32_t out_note(double before, double after)
{
    double w = after - before;
    if (!g_out.t0) g_out.t0 = before;
    ++g_out.n;
    if (!g_vsync || w < 0.5) w = 0;
    if (w > 0) {
        ++g_out.waits;
        g_out.waited += w;
        if (w > g_out.longest) g_out.longest = w;
        /* a display that holds every picture for 50 ms is not showing this window (minimised,
           another desktop); the game must not slow down for it */
        g_out.swap_sum += w;
        if (++g_out.swap_n == 30) {
            if (g_out.swap_sum / 30 > 50.0) {
                SDL_RenderSetVSync(g_ren, 0);
                g_vsync = 0;
                fprintf(stderr, "[host] screen: the display holds every picture for %.0f ms; vsync off\n", g_out.swap_sum / 30);
            }
            g_out.swap_n = 0;
            g_out.swap_sum = 0;
        }
    }
    if (after - g_out.t0 > 60000.0) out_report(after);
    return (uint32_t)(w * 1000.0);
}

/* Win32 message numbers (winuser.h) */
enum {
    WM_SIZE = 0x0005, WM_SETFOCUS = 0x0007, WM_KILLFOCUS = 0x0008, WM_CLOSE = 0x0010,
    WM_ACTIVATEAPP = 0x001C, WM_KEYDOWN = 0x0100, WM_KEYUP = 0x0101, WM_CHAR = 0x0102,
    WM_SYSKEYDOWN = 0x0104, WM_SYSKEYUP = 0x0105, WM_MOUSEMOVE = 0x0200, WM_LBUTTONDOWN = 0x0201,
    WM_LBUTTONUP = 0x0202, WM_RBUTTONDOWN = 0x0204, WM_RBUTTONUP = 0x0205, WM_MBUTTONDOWN = 0x0207,
    WM_MBUTTONUP = 0x0208, WM_MOUSEWHEEL = 0x020A,
};

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static void wav_open(uint32_t rate, uint32_t channels)
{
    const char *path = getenv("SM64_HOST_WAV");
    if (!path || !*path || g_wav) return;
    g_wav = fopen(path, "wb");
    if (!g_wav) return;
    uint8_t h[44] = "RIFF\0\0\0\0WAVEfmt \20\0\0\0\1\0";
    h[22] = (uint8_t)channels;
    put32(h + 24, rate);
    put32(h + 28, rate * channels * 2);
    h[32] = (uint8_t)(channels * 2);
    h[34] = 16;
    memcpy(h + 36, "data", 4);
    fwrite(h, 1, 44, g_wav);
}

static void wav_close(void)
{
    if (!g_wav) return;
    uint8_t v[4];
    put32(v, g_wav_bytes + 36);
    fseek(g_wav, 4, SEEK_SET);
    fwrite(v, 1, 4, g_wav);
    put32(v, g_wav_bytes);
    fseek(g_wav, 40, SEEK_SET);
    fwrite(v, 1, 4, g_wav);
    fclose(g_wav);
    g_wav = NULL;
}

static void sdl_up(void)
{
    if (g_sdl_up) return;
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0)
        host_fatal("SDL_Init: %s", SDL_GetError());
    g_sdl_up = 1;
}

void port_sdl_shutdown(void)
{
    if (!g_sdl_up) return;
    wav_close();
    if (g_audio) SDL_CloseAudioDevice(g_audio);
    if (g_pad) SDL_GameControllerClose(g_pad);
    out_report(out_ms());
    if (g_tex) SDL_DestroyTexture(g_tex);
    if (g_ren) SDL_DestroyRenderer(g_ren);
    if (g_win) SDL_DestroyWindow(g_win);
    g_audio = 0;
    g_pad = NULL;
    g_tex = NULL;
    g_ren = NULL;
    g_win = NULL;
    SDL_Quit();
    g_sdl_up = 0;
}

/* ----------------------------------------------------------------- window */
u32 w2c_port_window_open(P *p, u32 w, u32 h, u32 title)
{
    (void)p;
    char t[256];
    sdl_up();
    mem_cstr(title, t, sizeof t);
    if (g_win) return 1;
    /* SM64_HOST_HIDDEN=1 (a test aid): the real driver and renderer, but the window never shows */
    const char *hide = getenv("SM64_HOST_HIDDEN");
    /* SM64_HOST_WINDOW=1280x720: that size whatever the game asks for, as on the PS3 */
    const char *size = getenv("SM64_HOST_WINDOW");
    unsigned fw, fh;
    if (size && sscanf(size, "%ux%u", &fw, &fh) == 2) { w = fw; h = fh; }
    g_win = SDL_CreateWindow(t[0] ? t : "SM64DS", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             (int)w ? (int)w : 1024, (int)h ? (int)h : 768,
                             SDL_WINDOW_RESIZABLE | (hide && hide[0] == '1' ? SDL_WINDOW_HIDDEN : 0));
    if (!g_win) {
        fprintf(stderr, "[host] SDL_CreateWindow: %s\n", SDL_GetError());
        return 0;
    }
    /* A picture goes up at the display's next refresh and no refresh shows half of two
       (SM64_HOST_VSYNC=0: at once). Not for a hidden run: SDL would act out a display's
       pace there, and testaid.c has its own. */
    const char *vs = getenv("SM64_HOST_VSYNC"), *drv = SDL_GetCurrentVideoDriver();
    g_vsync = !(vs && vs[0] == '0') && !(drv && !strcmp(drv, "dummy"));
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED | (g_vsync ? SDL_RENDERER_PRESENTVSYNC : 0));
    if (!g_ren) {
        g_vsync = 0;
        g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!g_ren) {
        fprintf(stderr, "[host] SDL_CreateRenderer: %s\n", SDL_GetError());
        return 0;
    }
    SDL_SetRenderDrawColor(g_ren, 0, 0, 0, 255);
    SDL_RenderClear(g_ren);
    SDL_RenderPresent(g_ren);
    return 1;
}

void w2c_port_window_size(P *p, u32 pw, u32 ph)
{
    (void)p;
    int w = 0, h = 0;
    if (g_win) SDL_GetWindowSize(g_win, &w, &h);
    if (pw && mem_ok(pw, 4)) st32(pw, (u32)w);
    if (ph && mem_ok(ph, 4)) st32(ph, (u32)h);
}

u32 w2c_port_present(P *p, u32 src, u32 sw, u32 sh, u32 stride_u, u32 dx, u32 dy, u32 dw, u32 dh)
{
    (void)p;
    if (!g_ren || !sw || !sh || sw > 8192 || sh > 8192) return 0;
    int32_t stride = (int32_t)stride_u;
    if (!g_tex || g_tw != (int)sw || g_th != (int)sh) {
        if (g_tex) SDL_DestroyTexture(g_tex);
        g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, (int)sw, (int)sh);
        if (!g_tex) return 0;
        SDL_SetTextureBlendMode(g_tex, SDL_BLENDMODE_NONE);   /* X is not alpha */
        g_tw = (int)sw;
        g_th = (int)sh;
    }
    void *pix;
    int pitch;
    if (SDL_LockTexture(g_tex, NULL, &pix, &pitch) != 0) return 0;
    for (u32 y = 0; y < sh; ++y) {
        int64_t row = (int64_t)src + (int64_t)y * stride;   /* stride < 0: bottom-up rows */
        uint8_t *dst = (uint8_t *)pix + (size_t)y * (size_t)pitch;
        if (row < 0 || !mem_ok((u32)row, 4ull * sw)) memset(dst, 0, 4u * sw);
        else memcpy(dst, mem_at((u32)row, 4u * sw), 4u * sw);
    }
    uint32_t waited = aid_present(pix, (int)sw, (int)sh, pitch);
    SDL_Rect d = {(int)(int32_t)dx, (int)(int32_t)dy, (int)(int32_t)dw, (int)(int32_t)dh};
    /* with the last picture still waiting, a driver may hold any of these calls, not only the swap */
    double before = out_ms();
    SDL_UnlockTexture(g_tex);
    SDL_RenderClear(g_ren);
    SDL_RenderCopy(g_ren, g_tex, NULL, &d);
    SDL_RenderPresent(g_ren);
    return waited + out_note(before, out_ms());
}

/* ----------------------------------------------------------------- keyboard */
static int vk_of(SDL_Scancode s)
{
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) return 'A' + (s - SDL_SCANCODE_A);
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_9) return '1' + (s - SDL_SCANCODE_1);
    if (s == SDL_SCANCODE_0) return '0';
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F12) return 0x70 + (s - SDL_SCANCODE_F1);
    if (s >= SDL_SCANCODE_KP_1 && s <= SDL_SCANCODE_KP_9) return 0x61 + (s - SDL_SCANCODE_KP_1);
    switch (s) {
    case SDL_SCANCODE_KP_0: return 0x60;
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return 0x0D;
    case SDL_SCANCODE_ESCAPE: return 0x1B;
    case SDL_SCANCODE_BACKSPACE: return 0x08;
    case SDL_SCANCODE_TAB: return 0x09;
    case SDL_SCANCODE_SPACE: return 0x20;
    case SDL_SCANCODE_LEFT: return 0x25;
    case SDL_SCANCODE_UP: return 0x26;
    case SDL_SCANCODE_RIGHT: return 0x27;
    case SDL_SCANCODE_DOWN: return 0x28;
    case SDL_SCANCODE_LSHIFT: return 0xA0;
    case SDL_SCANCODE_RSHIFT: return 0xA1;
    case SDL_SCANCODE_LCTRL: return 0xA2;
    case SDL_SCANCODE_RCTRL: return 0xA3;
    case SDL_SCANCODE_LALT: return 0xA4;
    case SDL_SCANCODE_RALT: return 0xA5;
    case SDL_SCANCODE_INSERT: return 0x2D;
    case SDL_SCANCODE_DELETE: return 0x2E;
    case SDL_SCANCODE_HOME: return 0x24;
    case SDL_SCANCODE_END: return 0x23;
    case SDL_SCANCODE_PAGEUP: return 0x21;
    case SDL_SCANCODE_PAGEDOWN: return 0x22;
    case SDL_SCANCODE_PAUSE: return 0x13;
    case SDL_SCANCODE_CAPSLOCK: return 0x14;
    case SDL_SCANCODE_PRINTSCREEN: return 0x2C;
    case SDL_SCANCODE_SCROLLLOCK: return 0x91;
    case SDL_SCANCODE_NUMLOCKCLEAR: return 0x90;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x6A;
    case SDL_SCANCODE_KP_PLUS: return 0x6B;
    case SDL_SCANCODE_KP_MINUS: return 0x6D;
    case SDL_SCANCODE_KP_PERIOD: return 0x6E;
    case SDL_SCANCODE_KP_DIVIDE: return 0x6F;
    case SDL_SCANCODE_SEMICOLON: return 0xBA;
    case SDL_SCANCODE_EQUALS: return 0xBB;
    case SDL_SCANCODE_COMMA: return 0xBC;
    case SDL_SCANCODE_MINUS: return 0xBD;
    case SDL_SCANCODE_PERIOD: return 0xBE;
    case SDL_SCANCODE_SLASH: return 0xBF;
    case SDL_SCANCODE_GRAVE: return 0xC0;
    case SDL_SCANCODE_LEFTBRACKET: return 0xDB;
    case SDL_SCANCODE_BACKSLASH: return 0xDC;
    case SDL_SCANCODE_RIGHTBRACKET: return 0xDD;
    case SDL_SCANCODE_APOSTROPHE: return 0xDE;
    default: return 0;
    }
}

int host_vk_by_name(const char *name) { return vk_of(SDL_GetScancodeFromName(name)); }

u32 w2c_port_key_state(P *p, u32 vk)
{
    (void)p;
    if (aid_key((int)vk)) return 0x8000;
    if (!g_sdl_up) return 0;
    int n = 0;
    const Uint8 *ks = SDL_GetKeyboardState(&n);
    for (int s = 0; s < n; ++s) {
        if (!ks[s]) continue;
        int v = vk_of((SDL_Scancode)s);
        if (!v) continue;
        if ((u32)v == vk || (u32)aid_vk_msg(v) == vk) return 0x8000;
    }
    if (vk >= 1 && vk <= 4) {   /* VK_LBUTTON, VK_RBUTTON, VK_CANCEL, VK_MBUTTON */
        Uint32 b = SDL_GetMouseState(NULL, NULL);
        if ((vk == 1 && (b & SDL_BUTTON_LMASK)) || (vk == 2 && (b & SDL_BUTTON_RMASK)) ||
            (vk == 4 && (b & SDL_BUTTON_MMASK)))
            return 0x8000;
    }
    return 0;
}

/* ----------------------------------------------------------------- events */
static u32 lparam_xy(int x, int y) { return ((u32)(uint16_t)(int16_t)x) | ((u32)(uint16_t)(int16_t)y << 16); }

static u32 mk_buttons(Uint32 s)
{
    return ((s & SDL_BUTTON_LMASK) ? 1u : 0) | ((s & SDL_BUTTON_RMASK) ? 2u : 0) |
           ((s & SDL_BUTTON_MMASK) ? 0x10u : 0) |
           ((SDL_GetModState() & KMOD_SHIFT) ? 4u : 0) | ((SDL_GetModState() & KMOD_CTRL) ? 8u : 0);
}

static void pad_open(int index)
{
    if (g_pad || !SDL_IsGameController(index)) return;
    g_pad = SDL_GameControllerOpen(index);
    if (g_pad) {
        g_pad_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad));
        fprintf(stderr, "[host] controller: %s\n", SDL_GameControllerName(g_pad));
    }
}

u32 w2c_port_poll_event(P *p, u32 ev)
{
    (void)p;
    if (!g_sdl_up || !mem_ok(ev, 12)) return 0;
    int aw, ah;
    if (g_win && aid_window(&aw, &ah)) SDL_SetWindowSize(g_win, aw, ah);
    u32 amsg, awp, alp;
    if (aid_poll(&amsg, &awp, &alp)) {
        st32(ev, amsg);
        st32(ev + 4, awp);
        st32(ev + 8, alp);
        return 1;
    }
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        u32 msg = 0, wp = 0, lp = 0;
        switch (e.type) {
        case SDL_QUIT:
            /* the module closes its window on WM_CLOSE; if it keeps ignoring us, go */
            if (++g_close_requests >= 3) host_exit(0);
            msg = WM_CLOSE;
            break;
        case SDL_WINDOWEVENT:
            switch (e.window.event) {
            case SDL_WINDOWEVENT_SIZE_CHANGED:
                msg = WM_SIZE;
                lp = lparam_xy(e.window.data1, e.window.data2);
                break;
            case SDL_WINDOWEVENT_MINIMIZED:
                msg = WM_SIZE;
                wp = 1;   /* SIZE_MINIMIZED */
                break;
            case SDL_WINDOWEVENT_FOCUS_GAINED:
                msg = WM_ACTIVATEAPP;
                wp = 1;
                break;
            case SDL_WINDOWEVENT_FOCUS_LOST:
                msg = WM_ACTIVATEAPP;
                wp = 0;
                break;
            }
            break;
        case SDL_KEYDOWN:
        case SDL_KEYUP: {
            int vk = vk_of(e.key.keysym.scancode);
            if (!vk) break;
            int up = e.type == SDL_KEYUP;
            int alt = (e.key.keysym.mod & KMOD_ALT) != 0 || vk == 0xA4 || vk == 0xA5;
            msg = up ? (alt ? WM_SYSKEYUP : WM_KEYUP) : (alt ? WM_SYSKEYDOWN : WM_KEYDOWN);
            wp = (u32)aid_vk_msg(vk);
            lp = 1u | ((u32)(e.key.keysym.scancode & 0xFF) << 16) | (alt ? 1u << 29 : 0) |
                 ((up || e.key.repeat) ? 1u << 30 : 0) | (up ? 1u << 31 : 0);
            break;
        }
        case SDL_MOUSEMOTION:
            msg = WM_MOUSEMOVE;
            wp = mk_buttons(e.motion.state);
            lp = lparam_xy(e.motion.x, e.motion.y);
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP: {
            int down = e.type == SDL_MOUSEBUTTONDOWN;
            if (e.button.button == SDL_BUTTON_LEFT) msg = down ? WM_LBUTTONDOWN : WM_LBUTTONUP;
            else if (e.button.button == SDL_BUTTON_RIGHT) msg = down ? WM_RBUTTONDOWN : WM_RBUTTONUP;
            else if (e.button.button == SDL_BUTTON_MIDDLE) msg = down ? WM_MBUTTONDOWN : WM_MBUTTONUP;
            wp = mk_buttons(SDL_GetMouseState(NULL, NULL));
            lp = lparam_xy(e.button.x, e.button.y);
            break;
        }
        case SDL_MOUSEWHEEL: {
            int x, y;
            SDL_GetMouseState(&x, &y);
            msg = WM_MOUSEWHEEL;
            wp = (u32)(uint16_t)(int16_t)(e.wheel.y * 120) << 16;
            lp = lparam_xy(x, y);
            break;
        }
        case SDL_CONTROLLERDEVICEADDED:
            pad_open(e.cdevice.which);
            break;
        case SDL_CONTROLLERDEVICEREMOVED:
            if (g_pad && e.cdevice.which == g_pad_id) {
                SDL_GameControllerClose(g_pad);
                g_pad = NULL;
                g_pad_id = -1;
                for (int i = 0; i < SDL_NumJoysticks(); ++i) pad_open(i);
            }
            break;
        }
        if (msg) {
            st32(ev, msg);
            st32(ev + 4, wp);
            st32(ev + 8, lp);
            return 1;
        }
    }
    return 0;
}

/* ----------------------------------------------------------------- controller */
u32 w2c_port_pad_read(P *p, u32 index, u32 out)
{
    (void)p;
    if (!mem_ok(out, 20)) return 0;
    mem_zero(out, 20);
    uint32_t abuttons;
    int16_t alx, aly;
    if (index == 0 && aid_pad(&abuttons, &alx, &aly)) {
        st32(out + 0, 1);
        st32(out + 4, abuttons);
        st16(out + 12, (uint16_t)alx);
        st16(out + 14, (uint16_t)aly);
        return 1;
    }
    if (!g_sdl_up || index != 0) return 0;
    if (!g_pad)
        for (int i = 0; i < SDL_NumJoysticks() && !g_pad; ++i) pad_open(i);
    if (!g_pad || !SDL_GameControllerGetAttached(g_pad)) return 0;
    static const struct { SDL_GameControllerButton b; u32 x; } map[] = {
        {SDL_CONTROLLER_BUTTON_DPAD_UP, 0x0001},   {SDL_CONTROLLER_BUTTON_DPAD_DOWN, 0x0002},
        {SDL_CONTROLLER_BUTTON_DPAD_LEFT, 0x0004}, {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 0x0008},
        {SDL_CONTROLLER_BUTTON_START, 0x0010},     {SDL_CONTROLLER_BUTTON_BACK, 0x0020},
        {SDL_CONTROLLER_BUTTON_LEFTSTICK, 0x0040}, {SDL_CONTROLLER_BUTTON_RIGHTSTICK, 0x0080},
        {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 0x0100}, {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 0x0200},
        {SDL_CONTROLLER_BUTTON_GUIDE, 0x0400},     {SDL_CONTROLLER_BUTTON_A, 0x1000},
        {SDL_CONTROLLER_BUTTON_B, 0x2000},         {SDL_CONTROLLER_BUTTON_X, 0x4000},
        {SDL_CONTROLLER_BUTTON_Y, 0x8000},
    };
    u32 buttons = 0;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; ++i)
        if (SDL_GameControllerGetButton(g_pad, map[i].b)) buttons |= map[i].x;
    int lt = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
    int rt = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
#define FLIP(v) ((int16_t)((v) <= -32767 ? 32767 : -(v)))   /* SDL +y is down, XInput +y is up */
    st32(out + 0, 1);
    st32(out + 4, buttons);
    st8(out + 8, (uint8_t)(lt <= 0 ? 0 : lt * 255 / 32767));
    st8(out + 9, (uint8_t)(rt <= 0 ? 0 : rt * 255 / 32767));
    st16(out + 12, (uint16_t)SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX));
    st16(out + 14, (uint16_t)FLIP(SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY)));
    st16(out + 16, (uint16_t)SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_RIGHTX));
    st16(out + 18, (uint16_t)FLIP(SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_RIGHTY)));
#undef FLIP
    return 1;
}

/* ----------------------------------------------------------------- sound */
u32 w2c_port_audio_open(P *p, u32 rate, u32 channels)
{
    (void)p;
    sdl_up();
    if (g_audio || g_audio_virtual) return 1;
    wav_open(rate, channels);
    if (host_turbo()) {
        g_audio_virtual = 1;
        g_audio_bps = (uint64_t)rate * channels * 2;
        g_audio_written = g_audio_done = 0;
        g_audio_at = host_now_ns();
        return 1;
    }
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof want);
    want.freq = (int)rate;
    want.format = AUDIO_S16LSB;
    want.channels = (Uint8)channels;
    want.samples = 1024;
    g_audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);   /* SDL converts to the device */
    if (!g_audio) {
        fprintf(stderr, "[host] audio: %s\n", SDL_GetError());
        return 0;
    }
    g_audio_written = 0;
    SDL_PauseAudioDevice(g_audio, 0);
    return 1;
}

static void virtual_audio_run(void)
{
    uint64_t now = host_now_ns();
    uint64_t due = (now - g_audio_at) / 1000 * g_audio_bps / 1000000;
    g_audio_at = now;
    if (due > g_audio_written - g_audio_done) due = g_audio_written - g_audio_done;
    g_audio_done += due;
}

void w2c_port_audio_write(P *p, u32 pcm, u32 bytes)
{
    (void)p;
    if ((!g_audio && !g_audio_virtual) || !bytes || !mem_ok(pcm, bytes)) return;
    if (g_wav) g_wav_bytes += (uint32_t)fwrite(mem_at(pcm, bytes), 1, bytes, g_wav);
    if (g_audio_virtual) {
        virtual_audio_run();
        g_audio_written += bytes;
        return;
    }
    if (SDL_QueueAudio(g_audio, mem_at(pcm, bytes), bytes) == 0) g_audio_written += bytes;
}

u64 w2c_port_audio_played(P *p)
{
    (void)p;
    if (g_audio_virtual) {
        virtual_audio_run();
        return g_audio_done & ~3ull;
    }
    if (!g_audio) return g_audio_written;
    uint64_t queued = SDL_GetQueuedAudioSize(g_audio);
    return g_audio_written > queued ? g_audio_written - queued : 0;
}

void w2c_port_audio_close(P *p)
{
    (void)p;
    if (g_audio) SDL_CloseAudioDevice(g_audio);
    g_audio = 0;
}

/* ----------------------------------------------------------------- odds and ends */
void w2c_port_log(P *p, u32 line)
{
    (void)p;
    char buf[2048];
    mem_cstr(line, buf, sizeof buf);
    size_t n = strlen(buf);
    fprintf(stderr, "%s%s", buf, n && buf[n - 1] == '\n' ? "" : "\n");
}

void w2c_port_fatal(P *p, u32 why)
{
    (void)p;
    char buf[2048];
    mem_cstr(why, buf, sizeof buf);
    host_fatal("module: %s", buf);
}
