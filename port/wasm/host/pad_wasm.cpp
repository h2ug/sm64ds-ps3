/* wasm32 build of hal/pad_backend.h: the pad comes from the host, already in the
 * XInput shape every reader of PortPadState was written against (button mask, two
 * sticks, two triggers). On the PS3 the host fills it from the DUALSHOCK 3 / Sixaxis
 * (io/pad.h analog mode); on the Linux test host from SDL's game controller. */
#include "hal/pad_backend.h"
#include "wasm/host/port_host.h"
#include <string.h>

static char g_name[64];
static unsigned long g_packet;

int port_pad_init(void) { return 1; }
void port_pad_device_changed(void) {}

/* Two players in a level (hal/two_players.cpp): each has a controller of their own (port_host.h, PORT_PAD_ALONE). In a menu, and with
   one player, all of them work as one. */
static int g_apart;
extern "C" void port_pads_apart(int on) { g_apart = on; }

static int poll(int index, PortPadState *out)
{
    PortHostPad p;
    memset(&p, 0, sizeof p);
    if (!port_host_pad_read(index, &p) || !p.connected) {
        memset(out, 0, sizeof *out);
        return 0;
    }
    out->packet = ++g_packet;
    out->buttons = (unsigned short)p.buttons;
    out->lt = p.lt;
    out->rt = p.rt;
    out->lx = p.lx;
    out->ly = p.ly;
    out->rx = p.rx;
    out->ry = p.ry;
    return 1;
}

int port_pad_poll(PortPadState *out) { return poll(g_apart ? PORT_PAD_ALONE : 0, out); }
extern "C" int port_pad_poll_second(PortPadState *out) { return poll(PORT_PAD_ALONE + 1, out); }

const char *port_pad_describe(void)
{
    if (!g_name[0] && !port_host_pad_name(0, g_name, (int)sizeof g_name))
        strcpy(g_name, "host pad");
    return g_name;
}

int port_pad_raw(PortPadRaw *out)
{
    memset(out, 0, sizeof *out);
    return 0;
}

int port_pad_set_layout(const HostPadLayout *) { return 1; }
int port_pad_selftest(void) { return 0; }
