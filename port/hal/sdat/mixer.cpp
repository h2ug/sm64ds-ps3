// 16 DS-style mixer channels.
//
// The envelope lives in the DS's own domain: a s32 amplitude in units of
// 1/128 of a tenth of a decibel, running from -92544 (= -723 * 128, i.e.
// -72.3 dB, the DS's silence floor) up to 0. Attack is multiplicative in
// that log domain, decay and release are linear in it, and the rate
// conversion Cnv_Fall below is the ARM7's. The 0..127 -> decibel table is the
// ARM7's square-law one (sd_cnv_vol in sdat.cpp has the address and the
// check against the cartridge).
//
// Resampling has two paths, chosen once per run (AudioQuality, lane AUDIOHQ1):
//   "ds"  32768 Hz, linear interpolation -- the DS's own mixer, bit-identical to
//         every earlier build. The loop below is the old one, untouched.
//   "hq"  48000 Hz, 4-point Hermite (Catmull-Rom) interpolation for sampled
//         voices; PSG voices stay stepped. About 14 flops per voice-sample
//         against 4 for linear: 16 voices at 48 kHz is ~11 Mflop/s, far below
//         the load of a 2008 laptop. The 192 Hz tick, every envelope, LFO, sweep
//         and fade are counted in ticks, never in output samples, so game time
//         is the same in both: only the frames per tick change (250 vs 170.67).
//
// This file also owns the 192 Hz sequencer clock: sd_mix_render slices its
// output at 192 Hz boundaries and ticks the sequencer and every envelope
// there. Driving the sequencer off the AUDIO clock rather than the video
// frame is what the ARM7 does, and it keeps tempo correct even when the
// window's frame rate is not 60.
#include "sdat.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

#include "sd_audio.h"
#if defined(PORT_PLATFORM_WASM)
#include "../../wasm/host/port_host.h"
#include "ntr/gx.h"   /* gx_parallel_rows: the mix on two threads */
#endif

// ---- the voice trace ----------------------------------------------------
//
// SM64DS_VOICE_TRACE=1. Every allocation and every release of a voice, with
// the reason, at all three levels a sound effect travels through:
//
//   arm9   the 16 voice records func_0204fc40 builds, handed out by
//          func_0204f364 and returned by func_0204f2d4, plus the 3D
//          positional slots func_02048720 hands out. This is the level the
//          game itself budgets against, and the only one that can answer
//          "why did Sound::Play refuse". Printed by sd_vtrace_arm9_census in
//          consumer.cpp, which is where those globals are reachable.
//   play   sequencer players starting, stopping and finishing.
//   chan   the 16 mixer channels, and every note that never got one.
//
// The switch is latched once (sd_mix_reset runs before any sound can) and
// every call site is behind SD_VT, so with the variable off this costs one
// predictable branch per event and nothing else.
extern "C" int g_voice_trace;
int g_voice_trace;

extern "C" {
int (*g_sdat_audio_quality)(void);
}

void sd_vtrace(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("[vt] ", stderr);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

namespace {

enum EnvState { ENV_OFF = 0, ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE };

const sd_s32 AMPL_MIN = -723 * 128;     // -72.3 dB, in 1/128 of 0.1 dB

struct Channel {
    int active;
    const sd_s16 *pcm;
    sd_u32 total, loopStart;
    int loop;
    int hold;           // PSG voice: steps its samples, no interpolation
    int muted;          // runs, ends and frees like any voice but adds nothing
    /* "hq" only. Whether a one-shot has run out is a fact the sequencer reads
       (a track parked on a duration-0 note waits for it) and the ROM sees
       through the player status, so it must happen on the same 192 Hz tick as
       in "ds" or game state would depend on the audio setting. The audio
       position (pos) cannot promise that, since it counts 48 kHz frames, so a
       shadow position counts what the 32768 Hz mixer would have counted:
       dsPos, advanced a whole tick at a time, decides when the voice ends. The
       audio side only goes quiet when it runs out (ended). */
    double dsPos;
    int ended;
    double pos, step;

    sd_s32 ampl;
    int state;
    int attackCoef, decayRate, sustainLevel, releaseRate;

    int volDb10;        // combined external volume, tenths of a dB (<= 0)
    int pan;            // 0..127
    int priority;
    unsigned seq;       // bumped on every start, so stale handles are inert

    /* THE CHANNEL'S OWN PITCH, as SM64DS's ARM7 composes it every frame in its
       channel update (0x037FC5F4..0x037FC668, called once per 192 Hz frame for
       every active channel whether or not a track still owns it):

           pitch = (key - root) * 64 + sweep + userPitch + lfo

       baseStep is the (key - root) term as a playback rate, userPitch the
       track's bend + ext pitch (ch+0x0E, written by the track update while the
       track owns the channel), and the sweep is the channel's own countdown
       (ch+0x32 sweepPitch, +0x18 sweepLength, +0x14 sweepCounter; 0x037FBC34):
       sweepPitch * (length - counter) / length while counter < length, the
       counter stepping once per frame. It is what portamento and the 0xE3
       sweep play through, and it keeps moving after the track lets go of the
       channel, which is why it lives here and not in the sequencer.

       pitchUnits is the total last turned into `step`, so a voice whose pitch
       did not move this frame costs no pow(). hasBase is 0 for a channel the
       sequencer never described (nothing then retunes it). */
    int hasBase;
    double baseStep;
    int userPitch;
    int sweepPitch, sweepLength, sweepCounter;
    int modPitch;       // the sweep (and modulation) share of pitchUnits
    int pitchUnits;

    /* THE CHANNEL'S LFO (ch+0x28: target, speed, depth, range, u16 delay;
       +0x2e delay counter, +0x30 phase counter), copied from the owning
       track's modulation fields every frame by the track update
       (0x037FD710..0x037FD724) and run by the channel update: value
       0x037FBEEC, step 0x037FBF3C, scaling 0x037FBB98. Target 0 bends the
       pitch, 1 the volume, 2 the pan; depth 0 is off, which is every voice
       that never asked for modulation. lfoDb10 / lfoPan are this frame's
       volume and pan terms, added at the render. */
    int lfoTarget, lfoSpeed, lfoDepth, lfoRange, lfoDelay;
    int lfoDelayCounter, lfoCounter;
    int lfoDb10, lfoPan;
};

Channel g_ch[SD_CHANNELS];
#ifndef PORT_ROM_CLEAN
/* LOGOSPEED1 proof instrument (dev builds only): SM64DS_MIX_VOICE_TRACE=<path>. One line per voice event with the mixer's output frame:
   start (wave, length, loop start, rate, first sample), cut (an audible voice replaced by a start), wrap (a loop seam: the last sample
   before it, the loop start sample and the one before it, the gain), end (a one-shot ran out: its last sample). A step in the output can
   then be put on the voice and the wave that made it. */
FILE *g_vtF;
int g_vtOn = -1;
unsigned long long g_vtNow;      /* output frame of the chunk being rendered */
static inline bool vt_on() {
    if (g_vtOn < 0) { const char *e = getenv("SM64DS_MIX_VOICE_TRACE"); g_vtF = (e && *e) ? fopen(e, "w") : 0; if (g_vtF) setvbuf(g_vtF, 0, _IONBF, 0); g_vtOn = g_vtF ? 1 : 0; }
    return g_vtOn > 0;
}
#endif

// Output frames per 192 Hz sequencer tick, as a fraction: g_tickAcc counts
// output frames * 192 and a tick is due each time it reaches g_mixRate.
int g_tickAcc;
unsigned long long g_tickIndex;     // ticks fired since sd_mix_reset
int g_mixRate = SD_MIX_RATE;
int g_hq;
int g_modeLatched;

// The ARM7 sound driver's attack table: the rate for attack values 0x6d..0x7f,
// indexed at 0x7f - a. port/tools/romdata.py emits it into romdata.c from the
// player's ARM7 program (extracted/arm7.bin, its ARM7_ROWS), and a ROM-clean
// build fills it from romdata.bin at the top of main(), before any note plays.
extern "C" unsigned char port_arm7_attack_table[19];

int cnv_attack(int a)
{
    if (a >= 0x6d) return port_arm7_attack_table[0x7f - a];
    return 255 - a;
}

int cnv_fall(int f)
{
    if (f == 0x7f) return 0xffff;       // instant
    if (f == 0x7e) return 0x3c00;
    if (f < 0x32) return f * 2 + 1;
    return 0x1e00 / (0x7e - f);
}

// Lane VOICE: the post-master-volume render hook. See sd_mix_render's tail.
void (*g_aux_render)(sd_s16 *, int);

void mode_latch(void)
{
    if (g_modeLatched) return;
    g_modeLatched = 1;
    int hq = 0;
    const char *e = getenv("SM64DS_AUDIO_HQ");
    if (e && *e) hq = e[0] != '0';
    else if (g_sdat_audio_quality) hq = g_sdat_audio_quality() != 0;
    g_hq = hq;
    g_mixRate = hq ? SD_MIX_RATE_HQ : SD_MIX_RATE;
    fprintf(stderr, "[audio] quality %s: mixing at %d Hz, %s resampler\n",
            hq ? "hq" : "ds", g_mixRate, hq ? "4-point Hermite" : "linear");
}

double db10_to_gain(int db10)
{
    if (db10 <= -723) return 0.0;
    if (db10 > 0) db10 = 0;
    return pow(10.0, db10 / 200.0);
}

}  // namespace

namespace { void ct_open(void); }   // SM64DS_CHAN_TRACE, below sd_mix_frame

// The output stage muted while a window of frames is re-run.
// Voices still start and envelopes still advance, so a sound that began
// inside the window is heard from where the re-run leaves it; only the bytes
// on the way to the device are zeroed. One int, read on the render path.
static volatile int g_host_mute = 0;
extern "C" void sd_host_mute(int on) { g_host_mute = on ? 1 : 0; }


int sd_mix_rate(void)
{
    mode_latch();
    return g_mixRate;
}

int sd_audio_hq(void)
{
    mode_latch();
    return g_hq;
}

void sd_mix_reset(void)
{
    static int latched;
    mode_latch();
    if (!latched) {
        latched = 1;
        g_voice_trace = getenv("SM64DS_VOICE_TRACE") != 0;
        ct_open();
    }
    memset(g_ch, 0, sizeof g_ch);
    g_tickAcc = 0;
    g_tickIndex = 0;
}

/* THE ROM'S OWN CHANNEL ALLOCATOR, transcribed from the ARM7 driver.
 *
 * The routine is at 0x037FC26C in the ARM7 image (arm7.bin offset 0x043D4;
 * the driver is autoloaded to 0x037F8000, so runtime = fileoff - 0x168 +
 * 0x037F8000). Its 16-channel table is at 0x038075C4, stride 0x54, with the
 * priority a u8 at +0x22 and the volume pair a u16 at +0x24.
 *
 * WHAT IT ACTUALLY DOES, and where this port used to differ:
 *
 *   1. IT SCANS IN A FIXED ORDER THAT IS NOT 0..15. The loop indexes a
 *      16-byte table at 0x03805964 (arm7.bin offset 0xDACC), one channel
 *      index per byte; port_arm7_scan_order below is that table, read from
 *      the player's ROM. Nothing in the ARM7 image ever writes it. It decides which
 *      channel wins a complete priority-and-volume tie, so scanning 0..15
 *      instead picks a different victim.
 *
 *   2. THERE IS NO "IS THIS CHANNEL BUSY" TEST. This port used to hand back
 *      the first inactive channel outright. The ROM has no such branch: a
 *      channel that has STOPPED is given priority 0 by the per-frame update
 *      (0x037FC5A8, 0x037FC6A4 and 0x037FC7AC all store 0 to +0x22), so it
 *      sorts to the front on its own and needs no special case. Matching that
 *      is why sd_mix_kill and the two envelope-end paths below now zero the
 *      priority.
 *
 *   3. STRICTLY LOWER PRIORITY WINS, then QUIETEST WINS. Equal priority is
 *      broken by the compare at 0x037FBD54, which returns -1 when the
 *      incumbent is LOUDER and the caller then takes the challenger. It is a
 *      STRICT less-than, so an exact tie keeps whichever came first in scan
 *      order. This port had no volume tie-break at all: it kept the lowest
 *      channel INDEX, which is what made channel 0 absorb 274 of the opening's
 *      1157 note starts while channel 15 took 37.
 *
 *   4. A CHANNEL IN ITS RELEASE TAIL KEEPS ITS FULL PRIORITY. It gets no
 *      discount; only a channel that has reached the floor drops to 0. So the
 *      release tails this mixer holds are faithful, and the thing that
 *      resolves them is (3): among equals the fading one is the quietest and
 *      is therefore the one taken.
 *
 *   5. ACCEPT IFF requested >= best. The final test is a single
 *      "cmp P, B / blt return NULL" at 0x037FC328, so an EQUAL priority may
 *      steal. This port already agreed here.
 *
 * The one place the port cannot be bit-exact: the ROM compares
 * (vol & 0xFF) << 4 >> shiftTable[vol >> 8], shiftTable = {0,1,2,4}, i.e. a
 * 0..127 volume paired with a hardware divider. This mixer collapses both into
 * a single logarithmic attenuation, so the ORDERING is identical but the
 * quantisation is finer: two channels the ROM would call exactly equal can be
 * ordered here. That can only change which of two equally loud, equal priority
 * channels is taken, never whether a note is dropped.
 */
// The scan order table, 16 bytes. port/tools/romdata.py emits it into
// romdata.c from the player's ARM7 program (its ARM7_ROWS), and a ROM-clean
// build fills it from romdata.bin at the top of main(), before any note plays,
// the same as port_arm7_attack_table above.
extern "C" unsigned char port_arm7_scan_order[SD_CHANNELS];

namespace {

/* The tie-break quantity, in tenths of a decibel of attenuation (always <= 0;
   quieter is smaller). c.ampl is the envelope in 1/128 of a tenth of a dB and
   c.volDb10 is the already-combined external volume. */
int chan_attenuation_db10(const Channel &c)
{
    return c.volDb10 + (int)(c.ampl / 128);
}

}  // namespace


/* THE CHANNEL SET A NOTE MAY TAKE. The allocator's first argument at
 * 0x037FC26C is the player's channel mask AND the note type's set, chosen at
 * the note-on (0x037FD49C): a sampled note any of the 16 (0xFFFF), a PSG
 * pulse note channels 8..13 (0x3F00), a PSG noise note channels 14 and 15
 * (0xC000). The scan below is the same one, skipping the channels outside the
 * set; a mask of 0xFFFF is the plain allocator. */
int sd_mix_alloc_mask(int priority, unsigned mask)
{
    int best = -1;
    for (int k = 0; k < SD_CHANNELS; k++) {
        const int i = port_arm7_scan_order[k];
        if (!(mask & (1u << i))) continue;
        if (best < 0) { best = i; continue; }   /* first candidate, outright */
        if (g_ch[i].priority > g_ch[best].priority) continue;
        if (g_ch[i].priority == g_ch[best].priority
            && chan_attenuation_db10(g_ch[i])
                   >= chan_attenuation_db10(g_ch[best]))
            continue;                           /* strict: a tie keeps the first */
        best = i;
    }
    if (best < 0) return -1;                    /* unreachable: 16 candidates */

    if (priority < g_ch[best].priority) {
        SD_VT("chan ALLOC FAILED: quietest lowest-priority channel is %d at "
              "priority %d, above the requested %d\n", best,
              g_ch[best].priority, priority);
        if (g_voice_trace) {
            /* "all 16 sounding" is not the same claim as "all 16 audible": a
               released channel still holds its slot, and its full priority,
               until its envelope reaches the floor. Printing the state next to
               the priority is what tells a genuinely busy scene apart from a
               pile of release tails. */
            static const char *st[] = { "off", "atk", "dec", "sus", "rel" };
            for (int i = 0; i < SD_CHANNELS; i++)
                sd_vtrace("    chan %2d: prio %3d, %s, atten %d dB10%s\n", i,
                          g_ch[i].priority,
                          st[g_ch[i].state >= 0 && g_ch[i].state <= 4
                             ? g_ch[i].state : 0],
                          chan_attenuation_db10(g_ch[i]),
                          g_ch[i].active ? "" : ", INACTIVE");
        }
        return -1;
    }
    if (g_ch[best].active) {
        SD_VT("chan %2d STOLEN for priority %d (victim priority %d, atten "
              "%d dB10)\n", best, priority, g_ch[best].priority,
              chan_attenuation_db10(g_ch[best]));
        sd_pd_end(best, g_ch[best].priority, "stolen");
    }
    g_ch[best].active = 0;
    return best;
}

void sd_mix_start(int ch, const SdatWave *w, const SdatNote *n,
                  int volume_db10, int pan, double rate, int priority)
{
    if (ch < 0 || ch >= SD_CHANNELS || !w || !w->pcm || !w->totalSamples) {
        SD_VT("chan %2d start REFUSED: empty wave\n", ch);
        return;
    }
    // The rate is the field an ear notices and a count cannot: it is sample
    // frames consumed per output frame, so 1.0 plays the wave at the pitch
    // it was recorded at and 0.25 is two octaves down AND four times as
    // long. "Pitched down and stretched and dragging on" is this one number
    // coming out small, and it belongs next to the length it multiplies.
    SD_VT("chan %2d start: %u samples%s, %d dB10, pan %d, prio %d, "
          "rate %.4f (%u Hz wave, %.0f ms)\n", ch,
          (unsigned)w->totalSamples, w->loop ? " looping" : "", volume_db10,
          pan, priority, rate, (unsigned)w->sampleRate,
          rate > 0.0 ? (double)w->totalSamples * 1000.0 / (rate * g_mixRate)
                     : 0.0);
    Channel &c = g_ch[ch];
#ifndef PORT_ROM_CLEAN
    if (vt_on()) {
        if (c.active && !c.ended && c.pcm) {
            const sd_u32 i = (sd_u32)c.pos < c.total ? (sd_u32)c.pos : c.total - 1;
            fprintf(g_vtF, "cut f=%llu ch=%d wave=%p v=%d atten=%d\n", g_vtNow, ch, (const void *)c.pcm, (int)c.pcm[i], (c.ampl >> 7) + c.volDb10);
        }
        {   /* SM64DS_MIX_VOICE_WAVES=<dir>: each wave's decoded samples once, as <dir>/w_<address>.raw (s16 mono), for an offline compare */
            static const char *wd = getenv("SM64DS_MIX_VOICE_WAVES");
            static std::vector<const void *> seen;
            bool got = false;
            for (const void *q : seen) if (q == (const void *)w->pcm) { got = true; break; }
            if (wd && *wd && !got) {
                seen.push_back((const void *)w->pcm);
                char path[512];
                snprintf(path, sizeof path, "%s/w_%p.raw", wd, (const void *)w->pcm);
                if (FILE *wf = fopen(path, "wb")) { fwrite(w->pcm, sizeof(sd_s16), w->totalSamples, wf); fclose(wf); }
            }
        }
        fprintf(g_vtF, "start f=%llu ch=%d wave=%p total=%u loop=%d ls=%u rate=%.4f hz=%u v0=%d db=%d\n", g_vtNow, ch, (const void *)w->pcm,
                (unsigned)w->totalSamples, w->loop, (unsigned)w->loopStart, rate, (unsigned)w->sampleRate, (int)w->pcm[0], volume_db10);
    }
#endif
    unsigned s = c.seq + 1;
    memset(&c, 0, sizeof c);
    c.seq = s;
    c.active = 1;
    c.pcm = w->pcm;
    c.total = w->totalSamples;
    c.loop = w->loop;
    c.loopStart = w->loopStart;
    c.pos = 0.0;
    c.step = rate;
    c.volDb10 = volume_db10;
    c.pan = pan < 0 ? 0 : (pan > 127 ? 127 : pan);
    c.priority = priority;
    /* The LFO defaults the channel setup gives every new voice (0x037FBFBC:
       target pitch, speed 16, depth 0, range 1, delay 0) and the counters the
       start clears (0x037FBFAC). */
    c.lfoSpeed = 16;
    c.lfoRange = 1;

    c.ampl = AMPL_MIN;
    c.state = ENV_ATTACK;
    c.attackCoef  = cnv_attack(n ? n->attack : 127);
    c.decayRate   = cnv_fall(n ? n->decay : 127);
    c.releaseRate = cnv_fall(n ? n->release : 127);
    c.sustainLevel = sd_cnv_vol(n ? n->sustain : 127) * 128;
}

/* A PSG voice (pulse or noise) is stepped, not interpolated: the hardware
   channel holds one sample per timer period and the pulse's edges stay edges. */
void sd_mix_set_hold(int ch)
{
    if (ch >= 0 && ch < SD_CHANNELS) g_ch[ch].hold = 1;
}

void sd_mix_set_mute(int ch)
{
    if (ch >= 0 && ch < SD_CHANNELS) g_ch[ch].muted = 1;
}

void sd_mix_set(int ch, int volume_db10, int pan, double rate)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    g_ch[ch].volDb10 = volume_db10;
    g_ch[ch].pan = pan < 0 ? 0 : (pan > 127 ? 127 : pan);
    if (rate > 0.0) g_ch[ch].step = rate;
}

void sd_mix_set_pan(int ch, int pan)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    g_ch[ch].pan = pan < 0 ? 0 : (pan > 127 ? 127 : pan);
}

void sd_mix_set_vol(int ch, int volume_db10)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    g_ch[ch].volDb10 = volume_db10 < -723 ? -723
                     : (volume_db10 > 0 ? 0 : volume_db10);
}

// Retune a voice already sounding. TRACK_PARAM 0x0c arrives every frame for a
// moving sound, so the pitch of a voice has to be changeable without touching
// its level or its pan -- sd_mix_set above writes all three, and the two the
// caller did not mean to change would ride along.
void sd_mix_set_rate(int ch, double rate)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    if (rate > 0.0) g_ch[ch].step = rate;
}

namespace {

/* 1/64 of a semitone as a playback-rate multiplier. The same expression the
   sequencer has always used (sseq.cpp pitch_units_scale), so a voice whose
   pitch terms are all zero apart from the track's comes out at the rate it
   always did, to the last bit. */
double units_scale(int units)
{
    return pow(2.0, (double)units / 64.0 / 12.0);
}

/* Turn the channel's total pitch into its playback rate, if it moved. The
   same refusal the sequencer applies at the note-on: a rate outside (0, 64]
   is left where it was rather than stopping a voice that is sounding. */
void apply_pitch(Channel &c)
{
    if (!c.hasBase) return;
    const int units = c.userPitch + c.modPitch;
    if (units == c.pitchUnits) return;
    c.pitchUnits = units;
    const double rate = c.baseStep * units_scale(units);
    if (rate > 0.0 && rate <= 64.0) c.step = rate;
}

}  // namespace

/* The note-on half of the channel's pitch: its (key - root) rate and the
   track pitch it starts under. The caller has already started the channel at
   baseStep * scale(userPitch), so this records the parts without moving it. */
void sd_mix_set_pitch_base(int ch, double baseStep, int userPitch)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    Channel &c = g_ch[ch];
    if (baseStep <= 0.0) {          // own pitch: no key, bend, sweep or LFO term
        c.hasBase = 0;
        c.userPitch = c.modPitch = c.pitchUnits = 0;
        return;
    }
    c.hasBase = 1;
    c.baseStep = baseStep;
    c.userPitch = userPitch;
    c.modPitch = 0;             // the rate the caller set carries no sweep yet
    c.pitchUnits = userPitch;
}

/* ch+0x0E, the track's bend + ext pitch. Applied at once, as the port's
   TRACK_PARAM 0x0c path always has been. */
void sd_mix_set_user_pitch(int ch, int units)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    g_ch[ch].userPitch = units;
    apply_pitch(g_ch[ch]);
}

/* The sweep a note starts with (the note-on at 0x037FD5B8..0x037FD61C):
   sweepPitch in 1/64 semitones, sweepLength in 192 Hz frames, the counter
   back to 0. The first frame plays the whole offset. */
void sd_mix_set_sweep(int ch, int sweepPitch, int sweepLength)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    Channel &c = g_ch[ch];
    c.sweepPitch = sweepPitch;
    c.sweepLength = sweepLength;
    c.sweepCounter = 0;
}

/* The track's envelope override (-1 = keep the instrument's), converted the
   way the ARM7's setters convert it: attack 0x037FC3FC (255 - a below 0x6d,
   the 19-entry table above), decay 0x037FC3E0 and release 0x037FC3BC
   (0x037FBDB4, cnv_fall here), sustain 0x037FC3D8 stored raw and turned into
   a level where the decay reads it. The sustain level uses the same
   conversion sd_mix_start gives the instrument's own sustain. */
void sd_mix_set_env(int ch, int attack, int decay, int sustain, int release)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    Channel &c = g_ch[ch];
    if (attack >= 0) c.attackCoef = cnv_attack(attack);
    if (decay >= 0) c.decayRate = cnv_fall(decay);
    if (sustain >= 0) c.sustainLevel = sd_cnv_vol(sustain) * 128;
    if (release >= 0) c.releaseRate = cnv_fall(release);
}

/* The track's modulation fields, as the track update copies them onto every
   channel it owns each frame. The counters are the channel's and are left
   alone. */
void sd_mix_set_lfo(int ch, int target, int speed, int depth, int range,
                    int delay)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    Channel &c = g_ch[ch];
    c.lfoTarget = target & 0xff;
    c.lfoSpeed = speed & 0xff;
    c.lfoDepth = depth & 0xff;
    c.lfoRange = range & 0xff;
    c.lfoDelay = delay & 0xffff;
}

namespace {

/* The ARM7's LFO sine, a 33-entry quarter wave: round(127 * sin(pi/2 * i/32)).
   The formula reproduces the cartridge's table (arm7.bin, just below the
   decibel table at 0x03805860) entry for entry. 0x037FB6F4 folds the 0..0x7f
   phase onto it. */
int lfo_sin(int x)
{
    static signed char t[33];
    static int built;
    if (!built) {
        built = 1;
        for (int i = 0; i <= 32; i++)
            t[i] = (signed char)floor(127.0 * sin(1.5707963267948966 * i / 32.0)
                                      + 0.5);
    }
    if (x < 0x20) return t[x];
    if (x < 0x40) return t[0x40 - x];
    if (x < 0x60) return -t[x - 0x40];
    return -t[0x20 - (x - 0x60)];
}

/* One frame of the channel's LFO: the value at the current phase, THEN the
   step (0x037FBB98 reads before it advances). Returns the raw
   sin * depth * range product; the caller scales it by target. */
int lfo_frame(Channel &c)
{
    int v = 0;
    if (c.lfoDepth != 0 && c.lfoDelayCounter >= c.lfoDelay)
        v = lfo_sin(c.lfoCounter >> 8) * c.lfoDepth * c.lfoRange;
    if (c.lfoDelayCounter < c.lfoDelay) {
        c.lfoDelayCounter++;
    } else {
        const int inc = c.lfoSpeed << 6;
        int hi = (c.lfoCounter + inc) >> 8;
        while (hi >= 0x80) hi -= 0x80;
        c.lfoCounter = ((c.lfoCounter + inc) & 0xff) | (hi << 8);
    }
    return v;
}

}  // namespace

/* The release rate this channel fades at, in the envelope's own units per
   192 Hz tick, and how many ticks it needs to reach the -72.3 dB floor from
   where it is now. A channel holds its slot and its full allocation priority
   for every one of those ticks -- the ARM7 only zeroes the priority once the
   floor is reached -- so this number is the difference between a tail and a
   leak. At rate 1 the fade is 92544 ticks, which is 482 seconds. */
int sd_mix_release_rate(int ch)
{
    if (ch < 0 || ch >= SD_CHANNELS) return 0;
    return g_ch[ch].releaseRate;
}

int sd_mix_release_ticks(int ch)
{
    if (ch < 0 || ch >= SD_CHANNELS) return 0;
    const int r = g_ch[ch].releaseRate;
    if (r <= 0) return -1;                  /* never gets there */
    const sd_s32 span = g_ch[ch].ampl - AMPL_MIN;
    if (span <= 0) return 0;
    return (int)(span / r) + 1;
}

void sd_mix_release(int ch, const char *why)
{
    if (ch < 0 || ch >= SD_CHANNELS || !g_ch[ch].active) return;
    SD_VT("chan %2d release: %s@", ch, why);
    g_ch[ch].state = ENV_RELEASE;
    /* A RELEASED CHANNEL COLLAPSES TO PRIORITY 1. This is the ARM7's, not a
       heuristic: ReleaseTrackChannels at 0x037FD948 does

           strb r4, [r6, #0x22]   ; ch->priority = 1   (r4 = 1)
           bl   0x037fc3b0        ; ch->envState  = 3  (RELEASE)

       and the note-length expiry path reaches the same state through the steal
       callback at 0x037FD744, whose reason-1 arm is "mov r1,#1 / strb r1,
       [r5,#0x22]". Priority 0 is NOT the same thing and is not interchangeable:
       the ROM reserves 0 for a channel that has been fully reclaimed, and uses
       1 for one that is still audibly fading.

       WHY IT MATTERS HERE. Releasing without dropping the priority is what made
       the opening's music disappear for six seconds. A sound-effect voice is
       allocated at cpr 96 + track 64 = 160. When its track ends, this port put
       it in ENV_RELEASE but left it sitting at 160, so it went on outranking
       the music -- which asks at 129 to 131 -- for the entire length of its
       fade, and with a slow release rate that is many seconds. Sixteen of those
       held every channel at once. On hardware the same voice is priority 1 the
       moment its track ends: still sounding, but the cheapest thing in the
       room, so the music takes the channel straight back.

       The old allocator hid this. It had no volume tie-break and would steal
       an equal-priority channel by index, so the music got channels back by
       accident. Making the allocator faithful removed the accident and left
       the real defect exposed. */
    g_ch[ch].priority = 1;
}

void sd_mix_kill(int ch, const char *why)
{
    if (ch < 0 || ch >= SD_CHANNELS) return;
    if (g_ch[ch].active) SD_VT("chan %2d kill: %s\n", ch, why);
    sd_pd_end(ch, g_ch[ch].priority, "kill");
    g_ch[ch].active = 0;
    g_ch[ch].state = ENV_OFF;
    g_ch[ch].priority = 0;   /* stopped sorts first, as on the ARM7 */
}

int sd_mix_active(int ch)
{
    return (ch >= 0 && ch < SD_CHANNELS) ? g_ch[ch].active : 0;
}

/* ---- SM64DS_CHAN_TRACE=<path> (or =1 for stderr): the per-frame channel trace --
 *
 * One line per sounding channel per 192 Hz frame IN WHICH ITS OUTPUT MOVED:
 * the playback rate, the total attenuation the render applies (envelope plus
 * external volume, tenths of a dB, floored at -723) and the pan. It is the
 * port's side of the question "does this voice bend / fade / move the way the
 * sequence data says", answered per frame rather than per note-on, which is
 * the one thing SM64DS_PITCH_DUMP cannot show: a voice whose pitch never moves
 * prints ONE line there whether or not the data asked it to move.
 *
 * Latched once, off by default, one predictable branch per frame when off. It
 * reads the channel state and writes nothing back. */
namespace {
FILE *g_ctFile;
int g_ctOn;
unsigned g_ctFrame;
struct CtLast { double rate; int vol, pan, state, on; };
CtLast g_ctLast[SD_CHANNELS];

void ct_open(void)
{
    static int latched;
    if (latched) return;
    latched = 1;
    const char *p = getenv("SM64DS_CHAN_TRACE");
    if (!p || !*p) return;
    g_ctFile = (!strcmp(p, "1") || !strcmp(p, "-")) ? stderr : fopen(p, "w");
    if (!g_ctFile) return;
    g_ctOn = 1;
    fprintf(g_ctFile, "[ct] f = 192 Hz frame; rate = sample frames per output "
            "frame at %d Hz; vol = envelope + external volume in tenths of a "
            "dB (-723 = silent); pan 0..127\n", g_mixRate);
}

void ct_frame(void)
{
    g_ctFrame++;
    static const char *st[] = { "off", "atk", "dec", "sus", "rel" };
    for (int i = 0; i < SD_CHANNELS; i++) {
        const Channel &c = g_ch[i];
        CtLast &l = g_ctLast[i];
        if (!c.active) {
            if (l.on) fprintf(g_ctFile, "[ct] f=%u ch=%d end\n", g_ctFrame, i);
            l.on = 0;
            continue;
        }
        int vol = (c.ampl >> 7) + c.volDb10 + c.lfoDb10;
        if (vol < -723) vol = -723;
        int pan = c.pan + c.lfoPan;
        pan = pan < 0 ? 0 : (pan > 127 ? 127 : pan);
        if (l.on && l.rate == c.step && l.vol == vol && l.pan == pan
            && l.state == c.state && c.seq == (unsigned)l.on)
            continue;
        fprintf(g_ctFile, "[ct] f=%u ch=%d %s rate=%.6f vol=%d pan=%d%s\n",
                g_ctFrame, i, st[c.state >= 0 && c.state <= 4 ? c.state : 0],
                c.step, vol, pan,
                (!l.on || c.seq != (unsigned)l.on) ? " start" : "");
        l.rate = c.step; l.vol = vol; l.pan = pan; l.state = c.state;
        l.on = (int)c.seq;
    }
}
}  // namespace

void sd_mix_frame(void)
{
    for (int i = 0; i < SD_CHANNELS; i++) {
        Channel &c = g_ch[i];
        if (!c.active) continue;
        /* The sweep term, 0x037FBC34: read at the current counter, then the
           counter steps. The division is the ROM's 64-bit signed one. */
        int sweep = 0;
        if (c.sweepPitch != 0 && c.sweepCounter < c.sweepLength) {
            sweep = (int)((long long)c.sweepPitch
                          * (c.sweepLength - c.sweepCounter) / c.sweepLength);
            c.sweepCounter++;
        }
        /* The LFO term, scaled by its target the ARM7's way (0x037FBBC4..:
           pitch and pan << 6, volume * 60, then >> 14 on the 64-bit value)
           and routed where the channel update routes it (0x037FC630..). */
        int lfoPitch = 0;
        c.lfoDb10 = 0;
        c.lfoPan = 0;
        const int lv = lfo_frame(c);
        if (lv != 0) {
            switch (c.lfoTarget) {
            case 0: lfoPitch = (int)(((long long)lv * 64) >> 14); break;
            case 1: c.lfoDb10 = (int)(((long long)lv * 60) >> 14); break;
            case 2: c.lfoPan = (int)(((long long)lv * 64) >> 14); break;
            default: break;
            }
        }
        c.modPitch = sweep + lfoPitch;
        apply_pitch(c);
        switch (c.state) {
        case ENV_ATTACK:
            /* ampl is negative and climbs toward 0 multiplicatively, the
               ARM7's way (0x037FBCC0..0x037FBCE8): -((-ampl * coef) >> 8),
               decay once it reads exactly 0. This used to divide by 255,
               which is a different curve -- slower for every attack
               coefficient, and never reaching 0 at all for coefficient 255
               (attack 0). */
            c.ampl = -(sd_s32)(((long long)(-c.ampl) * c.attackCoef) >> 8);
            if (c.ampl >= 0) { c.ampl = 0; c.state = ENV_DECAY; }
            break;
        case ENV_DECAY:
            c.ampl -= c.decayRate;
            if (c.ampl <= c.sustainLevel) {
                c.ampl = c.sustainLevel;
                c.state = ENV_SUSTAIN;
            }
            break;
        case ENV_SUSTAIN:
            break;
        case ENV_RELEASE:
            c.ampl -= c.releaseRate;
            if (c.ampl <= AMPL_MIN) {
                SD_VT("chan %2d off: envelope release reached silence\n", i);
                sd_pd_end(i, c.priority, "relfloor");
                c.active = 0;
                c.state = ENV_OFF;
                c.priority = 0;   /* reached the floor: priority 0 */
            }
            break;
        default:
            break;
        }
    }
    if (g_ctOn) ct_frame();
}

void sd_seq_frame(void);   // forward: the sequencer shares this clock

namespace {

enum { ST_MAX = 6, ST_CAP = 8192, ST_BLOCK = 1024 };









}  // namespace








namespace {

// Sampled voice, "hq" path: one voice, n frames, 4-point Hermite.
inline float pcm_at(const Channel &c, long long i)
{
    if (i < 0) return (float)c.pcm[0];
    if (i >= (long long)c.total) {
        if (c.loop && c.total > c.loopStart)
            i = (long long)c.loopStart + (i - (long long)c.total) % (long long)(c.total - c.loopStart);
        else
            return (float)c.pcm[c.total - 1];
    }
    return (float)c.pcm[i];
}

}  // namespace

/* The "ds" mixer's frame count for the tick that is about to fire: tick k lands
   on output frame ceil(k * 32768 / 192), and the tick before it on k-1. */
static inline unsigned long long ds_tick_frame(unsigned long long k)
{
    return (k * (unsigned long long)SD_MIX_RATE + 191ull) / 192ull;
}

static void hq_shadow_tick(void)
{
    const unsigned long long k = g_tickIndex;
    const double n = (double)(ds_tick_frame(k) - ds_tick_frame(k - 1));
    for (int i = 0; i < SD_CHANNELS; i++) {
        Channel &c = g_ch[i];
        if (!c.active || !c.pcm) continue;
        const double stepDs = c.step * (double)SD_MIX_RATE_HQ / (double)SD_MIX_RATE;
        const bool looping = c.loop && c.total > c.loopStart;
        /* The ds mixer tests the sample at the start of each frame, so it ran
           out during this tick iff the position at the tick's last frame is
           already past the end. */
        if (!looping && (sd_u32)(c.dsPos + (n - 1.0) * stepDs) >= c.total) {
            SD_VT("chan %2d off: sample ran out (%u samples, no loop)\n", i,
                  (unsigned)c.total);
            sd_pd_end(i, c.priority, "sampleend");
            c.active = 0;
            c.priority = 0;   /* stopped: priority 0 */
            continue;
        }
        c.dsPos += stepDs * n;
        if (looping && (sd_u32)c.dsPos >= c.total) {
            const double span = (double)(c.total - c.loopStart);
            c.dsPos = c.loopStart + fmod(c.dsPos - c.loopStart, span);
        }
    }
}

/* SM64DS_AUDIO_STATS=1: what the mixer costs. Wall-clock time spent inside
   sd_mix_render, against the audio it produced, printed once at exit. Off (and
   free of any clock call) unless asked for; tools/audiohq reads the line. */
namespace {
int g_stats = -1;
double g_statMs, g_statWorst;
unsigned long long g_statFrames;
unsigned g_statBlocks;

double stat_now_ms(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER n;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&n);
    return n.QuadPart * 1000.0 / f.QuadPart;
#else
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1.0e6;
#endif
}

void stat_report(void)
{
    if (!g_statBlocks) return;
    const double audioMs = 1000.0 * (double)g_statFrames / g_mixRate;
    fprintf(stderr, "[audio] stats: mix %.1f ms for %.2f s of audio at %d Hz = "
            "%.3f%% of real time (%u blocks, mean %.1f us, worst %.2f ms)\n",
            g_statMs, audioMs / 1000.0, g_mixRate, 100.0 * g_statMs / audioMs,
            g_statBlocks, 1000.0 * g_statMs / g_statBlocks, g_statWorst);
    fflush(stderr);
}
}  // namespace

/* Lane EGG1: the PRE-volume host render hook (hal/egg_audio.cpp: the title's small-logo clip). Nullable, for g_aux_render's
   reason (targets without the caller link this file too). Called once per render block, after the DS mixer and before the host
   master volume, so what it adds plays at the game's own volume and SM64DS_VOLUME=0 / the Volume setting at 0 silences it. */
static void (*g_pre_volume_render)(sd_s16 *, int, int);
void sd_mix_set_pre_volume_render(void (*fn)(sd_s16 *dst, int frames, int rate)) { g_pre_volume_render = fn; }

#if defined(PORT_PLATFORM_WASM)
/* ---- the "hq" voices on the two raster threads (PS3 playtest 2026-12-12: the mix was 19% of one processor) -------------
   Split by TIME, not by voice: every band mixes all the sounding voices, in the same order, into its own stretch of dst,
   so each output sample gets the same adds and clamps as on one thread and the sound is the same to the bit. A band that
   starts late steps the voice's position up to its first frame with the same additions and loop wraps. The bands only
   read the channels; the positions and the ended flags are written afterwards, on the caller. */
namespace {
struct MixVoice { Channel *c; double gl, gr, pos, endPos; bool ended; };
struct MixJob { MixVoice v[SD_CHANNELS]; int nv, n; sd_s16 *o; };

/* false when a voice without a loop runs out */
inline bool mix_pos_ok(const Channel &c, double &pos, sd_u32 &idx)
{
    idx = (sd_u32)pos;
    if (idx < c.total) return true;
    if (!c.loop || c.total <= c.loopStart) return false;
    pos = c.loopStart + fmod(pos - c.loopStart, (double)(c.total - c.loopStart));
    idx = (sd_u32)pos;
    return true;
}

void mix_band(void *ctx, int k0, int k1)
{
    MixJob &j = *static_cast<MixJob *>(ctx);
    for (int i = 0; i < j.nv; ++i) {
        MixVoice &v = j.v[i];
        const Channel &c = *v.c;
        const sd_s16 *const pcm = c.pcm;
        const sd_u32 ctotal = c.total;
        const bool hold = c.hold != 0;
        const double stp = c.step, gl = v.gl, gr = v.gr;
        double pos = v.pos;
        sd_u32 idx;
        bool live = true;
        for (int k = 0; k < k0 && live; ++k)
            if ((live = mix_pos_ok(c, pos, idx))) pos += stp;
        sd_s16 *o = j.o + k0 * 2;
        for (int k = k0; k < k1 && live; ++k, o += 2) {
            if (!(live = mix_pos_ok(c, pos, idx))) break;
            double s;
            if (hold) {
                s = (double)pcm[idx];
            } else {
                const float f = (float)(pos - (double)idx);
                float ym1, y0, y1, y2;
                if (idx >= 1 && idx + 2 < ctotal) {
                    ym1 = (float)pcm[idx - 1]; y0 = (float)pcm[idx];
                    y1 = (float)pcm[idx + 1];  y2 = (float)pcm[idx + 2];
                } else {
                    ym1 = pcm_at(c, (long long)idx - 1); y0 = pcm_at(c, idx);
                    y1 = pcm_at(c, (long long)idx + 1);  y2 = pcm_at(c, (long long)idx + 2);
                }
                s = (double)sd_hermite(ym1, y0, y1, y2, f);
            }
            sd_s32 l = (sd_s32)(o[0] + s * gl);
            sd_s32 r = (sd_s32)(o[1] + s * gr);
            o[0] = (sd_s16)(l < -32768 ? -32768 : (l > 32767 ? 32767 : l));
            o[1] = (sd_s16)(r < -32768 ? -32768 : (r > 32767 ? 32767 : r));
            pos += stp;
        }
        if (k1 == j.n) { v.endPos = pos; v.ended = !live; }   /* the band with the last frame: one writer per voice */
    }
}

/* The stretches on the host's own processors for them (the PS3's SPUs, port/wasm/host_ps3/spu/mix.c): the voices
   as words, gathered over a render call and sent together, as a round trip costs more than a short stretch.
   nwords = 0 asks whether there are such processors. 0: there are none, or they did not do it. */
extern "C" PORT_HOST_IMPORT(spu_mix) unsigned port_spu_mix(const uint32_t *words, unsigned nwords, unsigned stretches);

enum { SPU_MIX_WORDS = 6256, SPU_MIX_STRETCH = 3 + SD_CHANNELS * 12 };
uint32_t g_spu_w[SPU_MIX_WORDS];
unsigned g_spu_n, g_spu_stretches;

/* SM64DS_SPU_VERIFY=1: each gathered stretch is also mixed here into a buffer of its own, and the two are compared
   once the SPUs' job is back, so what is checked is the job as the game sends it. */
struct SpuRef { const sd_s16 *got; const sd_s16 *want; int n; };
SpuRef g_spu_ref[64];
sd_s16 g_spu_want[8192 * 2];
int g_spu_nref, g_spu_nwant;

void mix_spu_flush(void)
{
    const bool done = g_spu_n && port_spu_mix(g_spu_w, g_spu_n, g_spu_stretches);
    g_spu_n = g_spu_stretches = 0;
    static unsigned long stretches, wrong, samples, off, most;
    for (int r = 0; done && r < g_spu_nref; ++r) {
        const SpuRef &f = g_spu_ref[r];
        int worst = 0, count = 0;
        for (int i = 0; i < f.n * 2; ++i)
            if (f.got[i] != f.want[i]) { ++count; const int d = f.got[i] > f.want[i] ? f.got[i] - f.want[i] : f.want[i] - f.got[i]; if (d > worst) worst = d; }
        ++stretches;
        samples += f.n * 2;
        off += count;
        if ((unsigned long)worst > most) most = worst;
        if (count && ++wrong <= 3)
            std::fprintf(stderr, "[spu] mix stretch %lu: %d samples of %d differ, by %d at most\n", stretches, count, f.n * 2, worst);
        if (stretches == 1 || stretches % 1000 == 0)
            std::fprintf(stderr, "[spu] checked %lu stretches of sound: %lu differ (%lu of %lu samples, by %lu at most)\n",
                         stretches, wrong, off, samples, most);
    }
    g_spu_nref = g_spu_nwant = 0;
}

bool mix_on_spu(const MixJob &j)
{
    static_assert(SD_CHANNELS <= 32, "the SPU's job holds 32 voices");
    if (j.n > 1024 || !port_spu_mix(g_spu_w, 0, 0)) return false;
    if (g_spu_n + SPU_MIX_STRETCH > SPU_MIX_WORDS) mix_spu_flush();
    uint32_t *const w = g_spu_w;
    unsigned &n = g_spu_n;
    auto put = [&](uint32_t v) { w[n++] = v; };
    auto putd = [&](double d) { uint64_t u; std::memcpy(&u, &d, 8); put((uint32_t)(u >> 32)); put((uint32_t)u); };
    put((uint32_t)(uintptr_t)j.o); put((uint32_t)j.n); put((uint32_t)j.nv);
    for (int i = 0; i < j.nv; ++i) {
        const MixVoice &v = j.v[i];
        const Channel &c = *v.c;
        put((uint32_t)(uintptr_t)c.pcm); put(c.total); put(c.loopStart);
        put((c.loop ? 1u : 0u) | (c.hold ? 2u : 0u));
        putd(c.step); putd(v.gl); putd(v.gr); putd(v.pos);
    }
    ++g_spu_stretches;
    return true;
}

/* where each voice stands after the stretch: the same additions and loop wraps the band with the last frame makes */
void mix_advance(MixJob &j)
{
    for (int i = 0; i < j.nv; ++i) {
        MixVoice &v = j.v[i];
        double pos = v.pos;
        sd_u32 idx;
        bool live = true;
        for (int k = 0; k < j.n && live; ++k)
            if ((live = mix_pos_ok(*v.c, pos, idx))) pos += v.c->step;
        v.endPos = pos;
        v.ended = !live;
    }
}

/* one stretch between two sequencer ticks: the same voices, gains and end rules as the loop in sd_mix_render_body */
void mix_hq_split(sd_s16 *o, int n)
{
    static MixJob j;
    j.nv = 0; j.n = n; j.o = o;
    for (int i = 0; i < SD_CHANNELS; i++) {
        Channel &c = g_ch[i];
        if (!c.active || !c.pcm || c.ended || c.muted) continue;
        int total = (c.ampl >> 7) + c.volDb10 + c.lfoDb10;
        if (total < -723) total = -723;
        const double g = db10_to_gain(total);
        if (g <= 0.0) continue;
        int pan = c.pan + c.lfoPan;
        if (pan < 0) pan = 0;
        if (pan > 127) pan = 127;
        j.v[j.nv++] = MixVoice{ &c, g * (127 - pan) / 127.0, g * pan / 127.0, c.pos, c.pos, false };
    }
    if (!j.nv) return;
    static int par = -2;
    if (par == -2) par = ntr::gx_menu_knob_value("SM64DS_MIX_PAR");   /* =0: one thread, for a before / after */
    static int spu = -2, check = -2;
    if (spu == -2) spu = ntr::gx_menu_knob_value("SM64DS_SPU");
    /* =1: both, and compare. Off unless asked for: gx_menu_knob_value answers "on" for a setting that is not there */
    if (check == -2) { const char *e = getenv("SM64DS_SPU_VERIFY"); check = e && *e && *e != '0' ? 1 : 0; }
    bool done = false;
    if (spu != 0) {
        const bool compare = check == 1 && n <= 1024;
        if (compare && (g_spu_nref == 64 || g_spu_nwant + n * 2 > 8192 * 2)) mix_spu_flush();
        done = mix_on_spu(j);
        if (done) mix_advance(j);
        if (done && compare) {
            sd_s16 *const want = g_spu_want + g_spu_nwant;
            std::memset(want, 0, (size_t)n * 4);   /* the mix is the first thing into dst: it starts from silence */
            j.o = want;
            ntr::gx_parallel_rows(n, 48, mix_band, &j, par);
            g_spu_ref[g_spu_nref++] = SpuRef{ o, want, n };
            g_spu_nwant += n * 2;
        }
    }
    if (!done) ntr::gx_parallel_rows(n, 48, mix_band, &j, par);
    for (int i = 0; i < j.nv; ++i) {
        j.v[i].c->pos = j.v[i].endPos;
        if (j.v[i].ended) j.v[i].c->ended = 1;   /* quiet from here; the shadow clock frees it */
    }
}
}  // namespace
#endif

static void sd_mix_render_body(sd_s16 *dst, int frames);

void sd_mix_render(sd_s16 *dst, int frames)
{
    if (g_stats < 0) {
        const char *e = getenv("SM64DS_AUDIO_STATS");
        g_stats = (e && *e && *e != '0') ? 1 : 0;
        if (g_stats) atexit(stat_report);
    }
    if (!g_stats) { sd_mix_render_body(dst, frames); return; }
    const double t0 = stat_now_ms();
    sd_mix_render_body(dst, frames);
    const double dt = stat_now_ms() - t0;
    g_statMs += dt;
    if (dt > g_statWorst) g_statWorst = dt;
    g_statFrames += (unsigned long long)frames;
    g_statBlocks++;
}

#ifndef PORT_ROM_CLEAN
/* LOGOSPEED1 proof instrument (dev builds only; absent from the kit): SM64DS_MIX_CLAMP_TRACE=<path>. The voice loops below add each voice
   into the s16 block with a clamp per voice, so a partial sum past full scale is cut even when the next voice would bring the sum back.
   With the knob set, the same voices are also summed in doubles (g_cw) and the two are compared once per render block: one line per block
   in which they differ by more than the per-voice truncation can explain (partial = samples cut by a per-voice clamp, final = samples whose
   whole sum is past full scale, max = the largest difference, peak = the largest whole sum), with the mixer's frame count. */
static int g_cwOn = -1;
static FILE *g_cwF;
static double g_cw[2048 * 2];
static unsigned long long g_cwFrames;
#endif
static void sd_mix_render_body(sd_s16 *dst, int frames)
{
    mode_latch();
    memset(dst, 0, (size_t)frames * 2 * sizeof(sd_s16));
#ifndef PORT_ROM_CLEAN
    if (g_cwOn < 0) {
        const char *e = getenv("SM64DS_MIX_CLAMP_TRACE");
        g_cwF = (e && *e) ? fopen(e, "w") : 0;
        g_cwOn = g_cwF ? 1 : 0;
    }
    const int cw = g_cwOn > 0 && frames <= 2048;
    (void)vt_on();
    const unsigned long long vtBase = g_vtNow;
    if (cw) memset(g_cw, 0, (size_t)frames * 2 * sizeof(double));
#endif
    int done = 0;
    while (done < frames) {
        // Frames remaining before the next 192 Hz boundary.
        int need = (g_mixRate - g_tickAcc + 191) / 192;
        if (need <= 0) need = 1;
        int n = frames - done;
        if (n > need) n = need;

        int first = 0;
#if defined(PORT_PLATFORM_WASM)
        bool traced = false;
#ifndef PORT_ROM_CLEAN
        traced = cw || g_vtOn > 0;   /* the proof instruments live in the one-thread loop */
#endif
        if (g_hq && !traced) { mix_hq_split(dst + done * 2, n); first = SD_CHANNELS; }
#endif
        for (int i = first; i < SD_CHANNELS; i++) {
            Channel &c = g_ch[i];
            if (!c.active || !c.pcm) continue;
            if (g_hq && (c.ended || c.muted)) continue;   // the shadow clock owns its end
            if (c.muted) {
                /* A voice of a sequence whose music a mod replaced: it keeps
                   its position and ends where it would, so channel use and
                   every status the ROM polls stay what they were, but it adds
                   nothing to the mix. */
                for (int k = 0; k < n; k++) {
                    sd_u32 idx = (sd_u32)c.pos;
                    if (idx >= c.total) {
                        if (c.loop && c.total > c.loopStart) {
                            double span = (double)(c.total - c.loopStart);
                            c.pos = c.loopStart + fmod(c.pos - c.loopStart, span);
                        } else {
                            SD_VT("chan %2d off: sample ran out (muted)\n", i);
                            sd_pd_end(i, c.priority, "sampleend");
                            c.active = 0;
                            c.priority = 0;
                            break;
                        }
                    }
                    c.pos += c.step;
                }
                continue;
            }
            int envDb10 = c.ampl >> 7;   /* 0x037FBD48: asr 7, not a divide */
            int total = envDb10 + c.volDb10 + c.lfoDb10;
            if (total < -723) total = -723;
            double g = db10_to_gain(total);
            if (g <= 0.0) continue;
            int pan = c.pan + c.lfoPan;
            if (pan < 0) pan = 0;
            if (pan > 127) pan = 127;
            double gl = g * (127 - pan) / 127.0;
            double gr = g * pan / 127.0;

            sd_s16 *o = dst + (done * 2);
            if (g_hq) {
                /* the voice's position and step in locals for the block (c.pos is written back at every way out, so a
                   caller sees the same value as when it was updated in place): the same adds in the same order, so the
                   samples are bit for bit the old ones, but no store to the struct per sample for the s16 stores to
                   possibly alias. */
                double pos = c.pos;
                const double stp = c.step;
                const sd_u32 ctotal = c.total;
                const sd_s16 *const pcm = c.pcm;
                const bool hold = c.hold != 0;
                for (int k = 0; k < n; k++, o += 2) {
                    sd_u32 idx = (sd_u32)pos;
                    if (idx >= ctotal) {
                        if (c.loop && ctotal > c.loopStart) {
                            double span = (double)(ctotal - c.loopStart);
                            pos = c.loopStart + fmod(pos - c.loopStart, span);
                            idx = (sd_u32)pos;
#ifndef PORT_ROM_CLEAN
                            if (g_vtOn > 0)
                                fprintf(g_vtF, "wrap f=%llu ch=%d wave=%p last=%d ls=%d pre=%d g=%.4f\n", g_vtNow + k, i, (const void *)c.pcm,
                                        (int)c.pcm[c.total - 1], (int)c.pcm[c.loopStart], c.loopStart ? (int)c.pcm[c.loopStart - 1] : 0, g);
#endif
                        } else {
#ifndef PORT_ROM_CLEAN
                            if (g_vtOn > 0)
                                fprintf(g_vtF, "end f=%llu ch=%d wave=%p last=%d g=%.4f\n", g_vtNow + k, i, (const void *)c.pcm, (int)c.pcm[c.total - 1], g);
#endif
                            c.ended = 1;      // quiet from here; the shadow clock frees it
                            break;
                        }
                    }
                    double s;
                    if (hold) {
                        s = (double)pcm[idx];
                    } else {
                        const float f = (float)(pos - (double)idx);
                        float ym1, y0, y1, y2;
                        if (idx >= 1 && idx + 2 < ctotal) {
                            ym1 = (float)pcm[idx - 1]; y0 = (float)pcm[idx];
                            y1 = (float)pcm[idx + 1];  y2 = (float)pcm[idx + 2];
                        } else {
                            ym1 = pcm_at(c, (long long)idx - 1); y0 = pcm_at(c, idx);
                            y1 = pcm_at(c, (long long)idx + 1);  y2 = pcm_at(c, (long long)idx + 2);
                        }
                        s = (double)sd_hermite(ym1, y0, y1, y2, f);
                    }
#ifndef PORT_ROM_CLEAN
                    if (cw) { g_cw[o - dst] += s * gl; g_cw[o - dst + 1] += s * gr; }
#endif
                    sd_s32 l = (sd_s32)(o[0] + s * gl);
                    sd_s32 r = (sd_s32)(o[1] + s * gr);
                    o[0] = (sd_s16)(l < -32768 ? -32768 : (l > 32767 ? 32767 : l));
                    o[1] = (sd_s16)(r < -32768 ? -32768 : (r > 32767 ? 32767 : r));
                    pos += stp;
                }
                c.pos = pos;
                continue;
            }
            for (int k = 0; k < n; k++, o += 2) {
                sd_u32 idx = (sd_u32)c.pos;
                if (idx >= c.total) {
                    if (c.loop && c.total > c.loopStart) {
                        double span = (double)(c.total - c.loopStart);
                        c.pos = c.loopStart + fmod(c.pos - c.loopStart, span);
                        idx = (sd_u32)c.pos;
                    } else {
                        SD_VT("chan %2d off: sample ran out (%u samples, "
                              "no loop)\n", i, (unsigned)c.total);
                        sd_pd_end(i, c.priority, "sampleend");
                        c.active = 0;
                        c.priority = 0;   /* stopped: priority 0 */
                        break;
                    }
                }
                double frac = c.pos - (double)idx;
                sd_s32 a = c.pcm[idx];
                sd_s32 b = (idx + 1 < c.total) ? c.pcm[idx + 1]
                         : (c.loop ? c.pcm[c.loopStart] : a);
                double s = c.hold ? (double)a : a + (b - a) * frac;
#ifndef PORT_ROM_CLEAN
                if (cw) { g_cw[o - dst] += s * gl; g_cw[o - dst + 1] += s * gr; }
#endif
                sd_s32 l = (sd_s32)(o[0] + s * gl);
                sd_s32 r = (sd_s32)(o[1] + s * gr);
                o[0] = (sd_s16)(l < -32768 ? -32768 : (l > 32767 ? 32767 : l));
                o[1] = (sd_s16)(r < -32768 ? -32768 : (r > 32767 ? 32767 : r));
                c.pos += c.step;
            }
        }


        done += n;
#ifndef PORT_ROM_CLEAN
        g_vtNow = vtBase + (unsigned long long)done;
#endif
        g_tickAcc += n * 192;
        while (g_tickAcc >= g_mixRate) {
            g_tickAcc -= g_mixRate;
            ++g_tickIndex;
            if (g_hq) hq_shadow_tick();
            sd_seq_frame();
            sd_mix_frame();
        }
    }
#if defined(PORT_PLATFORM_WASM)
    mix_spu_flush();   /* the stretches gathered for the SPUs are in dst before anything reads it */
#endif

#ifndef PORT_ROM_CLEAN
    if (cw) {
        int partial = 0, fin = 0;
        double mx = 0, pk = 0;
        for (int i = 0; i < frames * 2; i++) {
            const double w = g_cw[i];
            const double wc = w < -32768.0 ? -32768.0 : (w > 32767.0 ? 32767.0 : w);
            const double d = fabs((double)dst[i] - wc);
            if (fabs(w) > pk) pk = fabs(w);
            if (fabs(w) > 32767.0) ++fin;
            if (d > 24.0) { ++partial; if (d > mx) mx = d; }
        }
        if (partial || fin)
            fprintf(g_cwF, "frame=%llu frames=%d partial=%d final=%d max=%.0f peak=%.0f\n", g_cwFrames, frames, partial, fin, mx, pk);
        g_cwFrames += (unsigned long long)frames;
        static int flushes;
        if ((++flushes & 15) == 0) fflush(g_cwF);
    }
#endif
    if (g_pre_volume_render) g_pre_volume_render(dst, frames, g_mixRate);      // lane EGG1, see the hook's banner

    // Host master volume: one final scalar on the already-mixed stereo buffer.
    // This is the output stage, not the DS mixer -- every voice, envelope and
    // pan above stayed hardware-faithful; this only trims the summed result on
    // the way out (and so the .wav dump and the device hear the same level).
    // pct == 100 is a no-op fast path; pct == 0 zeroes (the old muted case).
    int pct = g_host_mute ? 0 : out_volume_pct();
    if (pct != 100) {
        for (int i = 0; i < frames * 2; i++) {
            sd_s32 s = (sd_s32)((long long)dst[i] * pct / 100);
            dst[i] = (sd_s16)(s < -32768 ? -32768 : (s > 32767 ? 32767 : s));
        }
    }

}

void sd_mix_set_aux_render(void (*fn)(sd_s16 *, int))
{
    g_aux_render = fn;
}


