/* port/wasm/host_linux/testaid.h -- unattended runs: see testaid.c. */
#ifndef PORT_WASM_HOST_LINUX_TESTAID_H
#define PORT_WASM_HOST_LINUX_TESTAID_H

#include <stdint.h>

void aid_init(void);
uint32_t aid_shown(void);
uint32_t aid_present(const uint8_t *bgrx, int w, int h, int pitch);   /* microseconds waited (SM64_HOST_DISPLAY) */
int aid_poll(uint32_t *msg, uint32_t *wp, uint32_t *lp);
int aid_key(int vk);
int aid_pad(uint32_t *buttons, int16_t *lx, int16_t *ly);

/* port_sdl.c: SDL scancode -> VK_*, and the generic code a window message carries */
int port_sdl_vk(int scancode);
int port_sdl_vk_msg(int vk);

#endif
