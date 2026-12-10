/* wasm32 build: the Direct3D 11 device, present path, GPU renderer and presenter
 * thread do not exist. Every entry point answers "off", which is the state those
 * files are in on a PC whose settings leave Renderer and PresentBackend at 0: the
 * CPU raster (ntr/gx.cpp) draws and the GDI-shaped present (StretchDIBits, served by
 * port/wasm/host/win32_shim.cpp) shows the frame. Compiled against the real headers
 * so a signature change in the port breaks this file rather than the link. */
#include "hal/gpu_device.h"
#include "hal/gpu_present.h"
#include "hal/gpu_raster.h"
#include "hal/presenter.h"

extern "C" {

/* hal/gpu_device.cpp */
int port_gpu_device_acquire(int) { return 0; }
void *port_gpu_device(void) { return 0; }
void *port_gpu_device_context(void) { return 0; }
const char *port_gpu_device_adapter(void) { return ""; }
int port_gpu_device_is_warp(void) { return 0; }
unsigned port_gpu_device_feature_level(void) { return 0; }
double port_gpu_device_create_ms(void) { return 0.0; }
int port_gpu_device_failed(void) { return 1; }
int port_gpu_exit_release(void) { return 0; }
void port_gpu_timer_span_begin(int) {}
void port_gpu_timer_span_end(int) {}
void port_gpu_timer_frame_end(void) {}
int port_gpu_timer_totals(double *card_ms, double *opaque_ms, double *present_ms,
                          unsigned long long *pictures, unsigned long long *dropped)
{
    if (card_ms) *card_ms = 0;
    if (opaque_ms) *opaque_ms = 0;
    if (present_ms) *present_ms = 0;
    if (pictures) *pictures = 0;
    if (dropped) *dropped = 0;
    return 0;
}
void port_gpu_device_address_rows(const char *, int) {}

/* hal/gpu_present.cpp */
int port_gpu_present_enabled(void) { return 0; }
int port_gpu_present_offscreen_mode(void) { return 0; }
int port_gpu_present_frame(void *, const void *, int, int, int, int, int, int, int, int, int, double, int) { return 0; }
int port_gpu_present_card_frame(void *, const void *, int, int, int, int, int, int, int, int, int, double, int) { return 0; }
int port_gpu_present_retained_frame(void *, const void *, int, int, int, int, int, int, int, int, double, int) { return 0; }
int port_gpu_present_retained_offscreen(const void *, int, int) { return 0; }
int port_gpu_present_card_offscreen(const void *, int, int, int) { return 0; }
void port_gpu_present_offscreen_frame(const void *, int, int, int) {}
void port_gpu_present_set_repeat(int) {}
int port_gpu_present_repeat_skip(int, int) { return 0; }

/* hal/gpu_raster.cpp */
void port_gpu_raster_configure(void) {}
int port_gpu_raster_active(void) { return 0; }
int port_gpu_card_held(void) { return 0; }
void port_gpu_raster_present_down(void) {}
void port_gpu_card_set_fade(int, int) {}
void port_gpu_card_set_mask(const unsigned char *, int, int, int) {}
void *port_gpu_card_compose(const unsigned int *, int) { return 0; }
void *port_gpu_card_retained_view(int) { return 0; }
void *port_gpu_card_compose_inter(const unsigned int *, int) { return 0; }
int port_gpu_card_fade_recorded(void) { return 0; }
void port_gpu_card_inter_fade(int, int) {}
void port_gpu_card_inter_fade256(int, int) {}
void port_gpu_card_set_fade256(int, int) {}
void port_gpu_card_inter_fade_off(void) {}
void port_gpu_card_inter_cut(const int *, const int *) {}
void port_gpu_card_inter_cut_closing(int) {}
void port_gpu_card_inter_glide(int, const int *, const int *, const int *, const int *, const int *) {}
void port_gpu_card_inter_tick(unsigned) {}
long long port_gpu_card_glide_pics(void) { return 0; }
void port_gpu_card_inter_scroll(const int *, int) {}
double port_gpu_raster_readback_ms(void) { return 0.0; }
int port_gpu_twod_ready(void) { return 0; }
void port_gpu_twod_reset(void) {}
int port_gpu_twod_begin(const PortTwodFrame *, unsigned char *, int, const unsigned *) { return 0; }
void port_gpu_twod_rects(const unsigned *, int) {}
void port_gpu_twod_bm_rect(int, int, int, int) {}
int port_gpu_twod_live(void) { return 0; }
void port_gpu_twod_fold(unsigned *, int) {}
void port_gpu_twod_check(const unsigned *, int, const unsigned char *, int, int) {}
int port_gpu_layer_ready(void) { return 0; }
unsigned *port_gpu_layer_begin(int, int, int) { return 0; }
unsigned *port_gpu_layer2(void) { return 0; }
int port_gpu_layer_end(int, int, int) { return 0; }

/* hal/presenter.cpp */
int presenter_enabled(void) { return 0; }
void *presenter_swap_device(void *) { return 0; }
void presenter_shutdown(void) {}
int presenter_begin(void *, void *, void *, int, int, int, double) { return 0; }
void presenter_set_grid_hz(double) {}
void presenter_end(void) {}
void presenter_exit_stop(void) {}
int presenter_running(void) { return 0; }
long long presenter_phase_qpc(void) { return 0; }
void *presenter_target(void) { return 0; }
void *presenter_target_texture(void) { return 0; }
void presenter_publish(int) {}
void presenter_set_target(long long) {}
double presenter_delay_ms(void) { return 0.0; }
int presenter_timed(void) { return 0; }
void presenter_note_work(double) {}
void presenter_note_ready(double) {}
int presenter_room(void) { return 0; }
int presenter_have_picture(int, int) { return 0; }
long presenter_error(void) { return 0; }
void presenter_stat_note(long long, int) {}
int presenter_stats_on(void) { return 0; }
void presenter_note_cam(const float *) {}
unsigned presenter_hash_texture(void *, void *, void *, int) { return 0; }
int presenter_hash_on(void) { return 0; }
void presenter_hash_log(const char *, long long, unsigned) {}

}
