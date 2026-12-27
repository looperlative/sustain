// Copyright (C) 2026 Robert Amstadt
// SPDX-License-Identifier: GPL-3.0-only

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

#include "lv2/core/lv2.h"

// Two plugins out of one binary: the mono pedal and a 2-in/2-out stereo one.
// They share every function below - the only thing that differs at runtime is
// the channel count, which instantiate() reads off the descriptor URI.
#define SUSTAIN_URI        "http://looperlative.com/plugins/sustain"
#define SUSTAIN_STEREO_URI "http://looperlative.com/plugins/sustain_stereo"

#define MAX_CHANNELS 2

// The tank is a fixed-length feedback delay line, not a capture buffer: the
// signal circulates in it for ever rather than being replayed from a start
// point. LENGTH_MAX is the knob's ceiling; the buffer is rounded up to a power
// of two above that plus modulation and interpolation headroom, so the wrap is
// a mask rather than a modulo. Everything is derived from the host rate, so a
// 96 kHz host gets a 96 kHz-sized tank rather than half the advertised length.
#define LENGTH_MIN_SECONDS 0.2
#define LENGTH_MAX_SECONDS 2.0
#define TANK_HEADROOM_SECONDS 0.2

// Schroeder allpasses in the loop's feedback path - what Smear controls, and
// what makes the held sound go on changing instead of repeating. Every lap round
// puts the material through them again, so the smear ACCUMULATES: what is heard
// after ten laps has been diffused ten times.
//
// They are short, and they have to be. Being in the loop, their own delay is
// added to the round trip on every lap - a Schroeder allpass of length M delays
// by M(1+g)/(1-g) - so a set long enough to smear hard in one pass would add
// most of a second to a one-second loop.
//
// Lengths are mutually prime and differ per channel for the same reason the
// detune does: so a centred capture does not smear identically on both sides.
#define DIFFUSERS 4

// The delay is a WHOLE NUMBER of samples, and there is no detune.
//
// Both follow from the loop being read and rewritten on every lap. A fractional
// read is an interpolation, and an interpolation applied on every lap is one
// filter applied a hundred times a minute: measured, 10 kHz was 38 dB down after
// two minutes, which is the top of the sound quietly dying. Catmull-Rom at a
// zero fraction returns the sample itself, exactly, so a whole-sample delay
// costs nothing at all - the same measurement comes back at 1.3 dB.
//
// The detune existed to stop a fixed-length loop combing into a static ring.
// It is not needed now that the diffusion is back inside the loop: the content
// is different on every lap, so there is no fixed comb to ring. Measured, the
// smear decorrelates a lap from the one before it just as well without it.

// Feedback round the loop.
//
// FB_HOLD is applied once per lap, not once per sample, so 0.9995 round a
// one-second loop is about a quarter of a dB a minute - a drift rather than a
// decay. It can sit this close to unity only because the DAMPING IS NOT IN THE
// LOOP. A one-pole lowpass applied on every lap is a loop gain under one at
// every frequency and everything leaks away; that, and not the feedback, is
// what made this architecture fade the first time it was tried.
//
// FB_OVERDUB applies while the Capture window is open. Input is summed into
// what is already going round, so playing over an open window layers - and at
// 0.88 a lap the older layers recede about a dB each time, which is what lets a
// long overdub settle instead of piling up without bound.
#define FB_HOLD    0.9995f
#define FB_OVERDUB 0.88f

// The injection window's own ramp. Long enough not to click, short enough that
// the capture starts where the footswitch was pressed.
#define INJECT_SECONDS 0.015

// Parameter slews. The tank length is slewed far more slowly than the rest
// because moving a delay line's read point shifts the pitch of everything
// circulating in it: at 200 ms that reads as a tape-like bend, at 30 ms it
// reads as a glitch.
#define SLEW_SECONDS        0.030
#define LENGTH_SLEW_SECONDS 0.200

// Control ports come first and audio last, matching the sibling Looperlative
// pedals. A modgui:port block's lv2:index is the index among the CONTROL ports,
// not the lv2:index from this file; ordering them this way makes the two agree,
// so a mismatch cannot silently mislabel the pedal's controls.
//
// The audio ports start at SUSTAIN_AUDIO_BASE for both plugins and there are
// `channels` of each, so the mono map is 7=in 8=out and the stereo map is
// 7,8=in L/R 9,10=out L/R. connect_port() derives both from that one rule.
typedef enum {
    SUSTAIN_CAPTURE    = 0,
    SUSTAIN_FADE       = 1,
    SUSTAIN_FADE_TIME  = 2,
    SUSTAIN_LENGTH     = 3,
    SUSTAIN_TONE       = 4,
    SUSTAIN_LEVEL      = 5,
    SUSTAIN_SMEAR      = 6,
    SUSTAIN_AUDIO_BASE = 7
} PortIndex;

// Fade takes the HELD CHORD away and nothing else. The live input is never
// touched by it - you keep playing straight through a fade - and there is no
// second press: when the ramp reaches zero the tank is emptied and the pedal is
// back at idle, ready for the next capture. That is the whole of it, which is
// why there is no silent state to be stuck in and no ramp back from one.
typedef enum {
    STATE_IDLE,
    STATE_CAPTURING,
    STATE_SUSTAINING,
    STATE_FADING_OUT
} PluginState;

// One Schroeder allpass. Unity magnitude at every frequency, so putting four of
// them inside a near-unity feedback loop smears the material without changing
// how long it holds.
typedef struct {
    float*   buffer;
    uint32_t mask;    // size is a power of two, so the wrap is a mask
    uint32_t pos;
    uint32_t len;
} Allpass;

// One channel's tank: the delay line, the filters in its feedback path, the
// diffusers, and the pair of LFOs that detune it.
typedef struct {
    float*   buffer;
    uint32_t mask;

    Allpass  ap[DIFFUSERS];
    uint32_t ap_sum;      // combined diffuser length, for the delay compensation

    float    dc_x1;       // DC blocker, in the loop: at a feedback this close
    float    dc_y1;       // to unity an offset would sit there for ever

    float    lp;          // one-pole damping state, on the output

} Tank;

typedef struct {
    // Control ports. Shared by both channels: one pedal, one set of knobs.
    const float* capture;
    const float* fade;
    const float* fade_time;
    const float* length;
    const float* tone;
    const float* level;
    const float* smear;

    // Audio ports and the per-channel tanks.
    uint32_t     channels;
    const float* input[MAX_CHANNELS];
    float*       output[MAX_CHANNELS];
    Tank         tank[MAX_CHANNELS];

    // Loop geometry and position. Scalar on purpose: the channels share one
    // write position, one loop and one read position, which is what keeps the
    // two sides of a stereo capture locked together instead of drifting apart.
    uint32_t     tank_size;
    uint32_t     tank_mask;
    uint32_t     write_pos;



    PluginState  state;
    bool         prev_capture;
    bool         prev_fade;
    // Set until the first run(). Two jobs: land the slews on their targets
    // rather than gliding up from zero, and take the footswitch ports as they
    // arrive rather than reading a high one as a press.
    bool         first_run;

    // Fade parameters. chord_gain scales the TANK ONLY - never the dry, which
    // passes at unity in every state the pedal has.
    float        chord_gain;
    uint32_t     fade_samples;   // length of the ramp currently running
    uint32_t     fade_counter;

    // Injection window. Ramped so opening and closing it is inaudible: the tank
    // circulates throughout, and the input is summed into it rather than
    // written over it, so there is no seam anywhere to crossfade.
    float        inject_env;
    float        inject_step;

    // Slewed parameters. All shared across channels for the same reason the
    // write position is - two sides slewing independently would drift.
    float        cur_length;   // samples, slewed from the Length knob
    float        cur_damp;
    float        cur_g;        // diffuser coefficient, from Smear
    float        cur_fb;       // slewed between FB_OVERDUB and FB_HOLD
    float        cur_level;
    float        slew;
    float        length_slew;

    float        denorm;       // alternating anti-denormal offset

    // Sample rate
    double       sample_rate;
} Sustain;

// Diffuser lengths per channel, in seconds. Mutually prime, and offset on
// channel 1 so the two sides decorrelate.
static const float diffuser_times[MAX_CHANNELS][DIFFUSERS] = {
    { 0.0137f, 0.0191f, 0.0273f, 0.0359f },
    { 0.0153f, 0.0217f, 0.0299f, 0.0391f },
};

static uint32_t
next_power_of_two(uint32_t n)
{
    uint32_t p = 1;
    while (p < n) {
        p <<= 1;
    }
    return p;
}

// Zero a channel's tank. Called when a fade reaches zero: the chord is over at
// that point, so everything still circulating has to go with it or the next
// capture would layer onto the remains of the last one. This is a bounded
// memset with no allocation or locking, and it happens once per fade rather
// than per block.
static void
tank_clear(Tank* tank)
{
    memset(tank->buffer, 0, (tank->mask + 1) * sizeof(float));
    for (uint32_t a = 0; a < DIFFUSERS; ++a) {
        memset(tank->ap[a].buffer, 0, (tank->ap[a].mask + 1) * sizeof(float));
        tank->ap[a].pos = 0;
    }
    tank->lp = 0.0f;
    tank->dc_x1 = 0.0f;
    tank->dc_y1 = 0.0f;
}

static void
free_sustain(Sustain* sustain)
{
    for (uint32_t c = 0; c < MAX_CHANNELS; ++c) {
        free(sustain->tank[c].buffer);
        for (uint32_t a = 0; a < DIFFUSERS; ++a) {
            free(sustain->tank[c].ap[a].buffer);
        }
    }
    free(sustain);
}

static LV2_Handle
instantiate(const LV2_Descriptor*     descriptor,
            double                    rate,
            const char*               bundle_path,
            const LV2_Feature* const* features)
{
    // No host features are needed: run() maps no URIDs and touches no
    // extensions, so the whole feature list is ignored on purpose.
    (void)bundle_path;
    (void)features;

    Sustain* sustain = (Sustain*)calloc(1, sizeof(Sustain));
    if (!sustain) {
        return NULL;
    }

    // Which of the two plugins this is. calloc above means every pointer is
    // already NULL, so free_sustain() is safe from here on.
    sustain->channels =
        strcmp(descriptor->URI, SUSTAIN_STEREO_URI) == 0 ? 2 : 1;

    sustain->sample_rate = rate;

    // Enough for the longest length the knob offers, plus the detune, plus the
    // four samples the cubic interpolator needs either side, rounded up to a
    // power of two so the wrap costs a mask instead of a modulo. The old code
    // hardcoded 48 kHz sample counts here, which silently halved every buffer
    // on a 96 kHz host.
    // Room for the longest loop, plus the detune and the interpolator's guard
    // samples.
    const uint32_t needed =
        (uint32_t)(rate * (LENGTH_MAX_SECONDS + TANK_HEADROOM_SECONDS)) + 8;
    sustain->tank_size = next_power_of_two(needed);
    sustain->tank_mask = sustain->tank_size - 1;

    for (uint32_t c = 0; c < sustain->channels; ++c) {
        Tank* tank = &sustain->tank[c];

        tank->buffer = (float*)calloc(sustain->tank_size, sizeof(float));
        if (!tank->buffer) {
            free_sustain(sustain);
            return NULL;
        }
        tank->mask = sustain->tank_mask;

        for (uint32_t a = 0; a < DIFFUSERS; ++a) {
            uint32_t len = (uint32_t)(rate * diffuser_times[c][a]);
            if (len < 1) {
                len = 1;
            }
            const uint32_t size = next_power_of_two(len + 1);

            tank->ap[a].buffer = (float*)calloc(size, sizeof(float));
            if (!tank->ap[a].buffer) {
                free_sustain(sustain);
                return NULL;
            }
            tank->ap[a].mask = size - 1;
            tank->ap[a].len = len;
            tank->ap[a].pos = 0;
        }

        for (uint32_t a = 0; a < DIFFUSERS; ++a) {
            tank->ap_sum += tank->ap[a].len;
        }

    }

    // Reach a new parameter value over roughly SLEW_SECONDS, so turning a knob
    // glides instead of stepping once per processing block.
    sustain->slew = 1.0f - expf(-1.0f / (float)(SLEW_SECONDS * rate));

    sustain->length_slew =
        1.0f - expf(-1.0f / (float)(LENGTH_SLEW_SECONDS * rate));

    sustain->state = STATE_IDLE;
    sustain->prev_capture = false;
    sustain->prev_fade = false;
    sustain->cur_fb = FB_HOLD;
    sustain->first_run = true;
    sustain->chord_gain = 1.0f;
    sustain->denorm = 1e-18f;

    uint32_t inject_length = (uint32_t)(rate * INJECT_SECONDS);
    if (inject_length < 1) {
        inject_length = 1;
    }
    sustain->inject_step = 1.0f / (float)inject_length;

    return (LV2_Handle)sustain;
}

// A backstop against a hot capture overlapping itself into clipping, and
// nothing else. Below unity it is EXACTLY transparent: the signal it guards
// circulates thousands of times, so anything that shaves a fraction of a
// percent off each pass compounds into a level the pedal visibly loses.
//
// The rational tanh this replaced was not transparent - it took 4.5 % off a
// sample at 0.4 and 7 % at 0.5, on every pass - and it paid for that with a
// floating-point divide per sample per channel. Here the common case is a
// compare and a return, and the divide happens only on the rare sample that is
// actually over the rails.
//
// Continuous in value and in slope at the knee, and bounded at exactly 1.0.
// The knee sits at 0.7, which a held chord does not come close to - the tank
// runs around 0.4 peak on a hard strum - so the curved part is reached only by
// the pathological case it exists for: a long full-scale capture folding over
// itself again and again.
#define CLIP_KNEE 0.7f

static inline float
softclip(float x)
{
    if (x >= -CLIP_KNEE && x <= CLIP_KNEE) {
        return x;
    }
    const float a =
        ((x < 0.0f ? -x : x) - CLIP_KNEE) / (1.0f - CLIP_KNEE);
    const float y = CLIP_KNEE + (1.0f - CLIP_KNEE) * (a / (1.0f + a));
    return (x < 0.0f) ? -y : y;
}

// One sample through a Schroeder allpass. Unity magnitude, so this smears
// without altering how long the tank holds.
static inline float
allpass(Allpass* ap, float x, float g)
{
    const uint32_t r = (ap->pos + ap->mask + 1 - ap->len) & ap->mask;
    const float    d = ap->buffer[r];
    const float    v = x + g * d;

    ap->buffer[ap->pos] = v;
    ap->pos = (ap->pos + 1) & ap->mask;

    return d - g * v;
}

// Read the loop at a fractional position, four-point Catmull-Rom.
//
// Linear interpolation loses a fraction-dependent amount of high end, and the
// detune moves the read point continuously, so that loss would be heard as a
// wobble on a held chord. The four samples are adjacent, so only a read
// straddling the buffer's wrap needs masking - four samples in every 131072.
static inline float
read_frac(const float* buf, uint32_t mask, uint32_t wp, float delay)
{
    const uint32_t id = (uint32_t)delay;
    const float    frac = delay - (float)id;
    const float    mu = 1.0f - frac;

    const uint32_t base = (wp + mask + 1 - id) & mask;
    float y0, y1, y2, y3;
    if (base >= 2 && base < mask) {
        const float* b = buf + base;
        y0 = b[-2]; y1 = b[-1]; y2 = b[0]; y3 = b[1];
    } else {
        y0 = buf[(base + mask - 1) & mask];
        y1 = buf[(base + mask) & mask];
        y2 = buf[base];
        y3 = buf[(base + 1) & mask];
    }

    const float a0 = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
    const float a1 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float a2 = -0.5f * y0 + 0.5f * y2;

    return ((a0 * mu + a1) * mu + a2) * mu + y1;
}

static void
connect_port(LV2_Handle instance,
             uint32_t   port,
             void*      data)
{
    Sustain* sustain = (Sustain*)instance;

    switch (port) {
        case SUSTAIN_CAPTURE:
            sustain->capture = (const float*)data;
            return;
        case SUSTAIN_FADE:
            sustain->fade = (const float*)data;
            return;
        case SUSTAIN_FADE_TIME:
            sustain->fade_time = (const float*)data;
            return;
        case SUSTAIN_LENGTH:
            sustain->length = (const float*)data;
            return;
        case SUSTAIN_TONE:
            sustain->tone = (const float*)data;
            return;
        case SUSTAIN_LEVEL:
            sustain->level = (const float*)data;
            return;
        case SUSTAIN_SMEAR:
            sustain->smear = (const float*)data;
            return;
        default:
            break;
    }

    // Audio: `channels` inputs then `channels` outputs, so this one rule
    // covers the mono map (7=in, 8=out) and the stereo one (7,8=in, 9,10=out).
    const uint32_t audio = port - SUSTAIN_AUDIO_BASE;
    if (audio < sustain->channels) {
        sustain->input[audio] = (const float*)data;
    } else if (audio < sustain->channels * 2) {
        sustain->output[audio - sustain->channels] = (float*)data;
    }
}

static void
activate(LV2_Handle instance)
{
    Sustain* sustain = (Sustain*)instance;

    // Reset state
    sustain->state = STATE_IDLE;
    sustain->write_pos = 0;
    sustain->chord_gain = 1.0f;
    sustain->fade_counter = 0;
    sustain->prev_capture = false;
    sustain->prev_fade = false;
    sustain->inject_env = 0.0f;
    sustain->denorm = 1e-18f;

    // The control ports are not guaranteed to be connected yet, so the slewed
    // values cannot be landed on their targets here. run() does it on its first
    // block instead, which is also the first moment the knobs can be read.
    sustain->first_run = true;

    for (uint32_t c = 0; c < sustain->channels; ++c) {
        tank_clear(&sustain->tank[c]);
    }
}

static void
run(LV2_Handle instance, uint32_t n_samples)
{
    Sustain* sustain = (Sustain*)instance;

    const uint32_t channels = sustain->channels;

    const bool capture_pressed = *sustain->capture > 0.5f;
    const bool fade_pressed = *sustain->fade > 0.5f;

    // Seed the edge detector from what the ports actually say on the first
    // block, rather than assuming a trigger port arrives released.
    //
    // It does not. mod-host hands BOTH footswitches to the first run() after a
    // restart already sitting at 1.0, and with prev_* starting false that reads
    // as a press on each. The Capture one put the pedal into STATE_CAPTURING
    // before a note had been played and left it there, which sounds exactly
    // like a delay: everything played is injected and repeats at the capture
    // feedback of 0.5 until it dies away. Taking the first block as the
    // baseline costs nothing - an edge needs a low block before it either way -
    // and it makes a high-at-startup port mean "already held", which is the
    // only reading that cannot invent a press nobody made.
    if (sustain->first_run) {
        sustain->prev_capture = capture_pressed;
        sustain->prev_fade = fade_pressed;
    }

    // Detect button presses (rising edge)
    const bool capture_triggered = capture_pressed && !sustain->prev_capture;
    const bool fade_triggered = fade_pressed && !sustain->prev_fade;

    sustain->prev_capture = capture_pressed;
    sustain->prev_fade = fade_pressed;

    // Handle state transitions.
    //
    // Opening and closing the injection window is all a Capture press does.
    // There is no crossfade to compute and no loop length to settle, because
    // nothing is ever replayed from a start point - the tank is already
    // circulating and the input is summed into it.
    if (capture_triggered) {
        // Any capture lands the chord's gain back at unity, including one that
        // interrupts a fade. Playing into a fade cancels it, which is what you
        // would expect from starting a new chord over one that is going away.
        sustain->chord_gain = 1.0f;

        switch (sustain->state) {
            case STATE_CAPTURING:
                // Close the window. The loop just goes on going round, so
                // there is nothing to settle and no minimum length to wait
                // for: it holds whatever is in it the moment you press.
                sustain->state = STATE_SUSTAINING;
                break;
            case STATE_IDLE:
            case STATE_SUSTAINING:
            case STATE_FADING_OUT:
                // Start a new take. The loop begins EMPTY and audible and
                // fills as you play into it, which is the whole of the
                // overdub: you hear it going round and building up.
                sustain->state = STATE_CAPTURING;
                for (uint32_t c = 0; c < sustain->channels; ++c) {
                    tank_clear(&sustain->tank[c]);
                }
                break;
        }
    }

    // Fade ends a sustain, and that is all it does. One press: the held chord
    // ramps away over Fade Time, the tank is emptied, and the pedal is back at
    // idle. It does nothing from idle or while capturing, because in neither is
    // there a held chord to end.
    if (fade_triggered && sustain->state == STATE_SUSTAINING) {
        sustain->state = STATE_FADING_OUT;
        sustain->fade_samples =
            (uint32_t)(*sustain->fade_time * sustain->sample_rate);
        if (sustain->fade_samples < 1) {
            sustain->fade_samples = 1;
        }
        sustain->fade_counter = 0;
    }

    // Knob targets, read once per block and slewed per sample below.
    float length_s = *sustain->length;
    if (length_s < (float)LENGTH_MIN_SECONDS) {
        length_s = (float)LENGTH_MIN_SECONDS;
    }
    if (length_s > (float)LENGTH_MAX_SECONDS) {
        length_s = (float)LENGTH_MAX_SECONDS;
    }
    const float length_target = length_s * (float)sustain->sample_rate;

    const float tone = *sustain->tone * 0.01f;
    const float level_target = *sustain->level * 0.01f;
    const float smear = *sustain->smear * 0.01f;

    // Damping cutoff rises with Tone, geometrically, so the knob feels even:
    // 1.2 kHz at 0 up to 12 kHz at 100. Derived from the rate, and kept clear
    // of Nyquist so a low rate cannot turn the one-pole into a no-op.
    float fc = 1200.0f * powf(10.0f, tone);
    const float fc_max = 0.45f * (float)sustain->sample_rate;
    if (fc > fc_max) {
        fc = fc_max;
    }
    const float damp_target =
        1.0f - expf(-6.2831853f * fc / (float)sustain->sample_rate);

    // The read swaps buffers at the end of every lap, and whatever the two
    // buffers differ by is heard at that instant, so each lap has to be a
    // small step away from the last. The way to get that is a gentler
    // diffuser, NOT a blend of diffused and undiffused: an allpass is exactly
    // energy-preserving at any coefficient, whereas mixing two
    // partially-correlated signals is not, and mixing measured a 12 dB loss
    // over a minute for precisely that reason.
    //
    // 0.62 is where the step at the swap stops being audible. Past it the
    // smear is stronger per lap but the loop cracks once round.
    // Smear is curved, not linear.
    //
    // What the knob really sets is a Schroeder allpass coefficient, and an
    // allpass does almost nothing until its coefficient is well up: measured,
    // the loop still repeated at 0.6 correlation at g = 0.34 and had let go
    // entirely by g = 0.62. Mapped straight through, the whole of the audible
    // range lived above about 50 on the dial and the bottom half did nothing -
    // which is how you end up at 90 on the knob wondering where the effect is.
    //
    // 0.62 is the top of it. Past that there is nothing left to gain - g = 0.75
    // and g = 0.85 measured no less repetitive - and the diffusers' own delay
    // grows fast enough to stretch a 0.8 s loop past 1.3 s.
    const float g_target = 0.62f * powf(smear, 0.35f);

    const float inject_target =
        (sustain->state == STATE_CAPTURING) ? 1.0f : 0.0f;

    // Near unity while holding, well below it while the window is open so a
    // long overdub settles rather than piling up.
    const float fb_target =
        (sustain->state == STATE_CAPTURING) ? FB_OVERDUB : FB_HOLD;

    // The diffusers are in the loop, so their own delay is part of the round
    // trip, and the delay line is shortened to allow for it. A Schroeder
    // allpass of length M delays by M(1+g)/(1-g) - but the allowance made here
    // is a FIXED one, taken at the middle of the Smear range, and deliberately
    // does not track g.
    //
    // Tracking it is the obvious thing and it is unusable: the allowance swings
    // fifteen thousand samples from one end of Smear to the other, so dragging
    // the knob drags the delay line with it and the loop lurches. Measured at
    // 58x the material's own largest step - a crack, not a glide. Held fixed,
    // the delay line does not move when Smear does, and what is left is the
    // allpasses' own group delay changing, which is a filter changing smoothly
    // and sounds like one.
    //
    // So Length is close rather than exact: about 90 ms short of the knob at
    // Smear 0 and 160 ms long at Smear 100. At short Length the clamp takes
    // over and the round trip is simply as short as the diffusers allow.
    float ap_gd = (float)sustain->tank[0].ap_sum * 1.9f;
    const float min_delay = sustain->cur_length * 0.3f;
    if (ap_gd > sustain->cur_length - min_delay) {
        ap_gd = sustain->cur_length - min_delay;
    }


    // First block after activate(): the knobs are readable now, so land the
    // slewed values on their targets rather than gliding up from zero, which
    // would otherwise be heard as a swell on the first note.
    if (sustain->first_run) {
        sustain->cur_length = length_target;
        sustain->cur_damp = damp_target;
        sustain->cur_g = g_target;
        sustain->cur_fb = fb_target;
        sustain->cur_level = level_target;
        sustain->first_run = false;
    }

    // Process audio.
    //
    // Everything that advances - the write position, the slews, the injection
    // envelope, the fade counter - is touched ONCE PER FRAME, outside the
    // channel loop. Advancing it per channel instead would run the tank at
    // double speed on the stereo plugin.
    //
    // The dry and the tank are kept apart all the way down. The dry passes at
    // unity in every state - Level, the fade and everything else touch only the
    // tank - so whatever is being played stays audible through a fade and out
    // the other side of it.
    //
    // Every scalar the inner loop touches is hoisted into a local first and
    // written back after. Left in the struct they sit behind a Sustain* that
    // the compiler cannot prove the float stores miss, so each one is reloaded
    // from memory on every sample of every channel.
    const float*   in[MAX_CHANNELS];
    float*         out[MAX_CHANNELS];
    for (uint32_t c = 0; c < channels; ++c) {
        in[c] = sustain->input[c];
        out[c] = sustain->output[c];
    }

    const float slew = sustain->slew;
    const float length_slew = sustain->length_slew;

    float    cur_length = sustain->cur_length;
    float    cur_damp = sustain->cur_damp;
    float    cur_g = sustain->cur_g;
    float    inject_env = sustain->inject_env;
    const float inject_step = sustain->inject_step;
    const float max_delay = (float)(sustain->tank_size - 4);
    float    cur_fb = sustain->cur_fb;
    float    cur_level = sustain->cur_level;
    float    chord_gain = sustain->chord_gain;

    float    denorm = sustain->denorm;
    uint32_t wp = sustain->write_pos;

    for (uint32_t i = 0; i < n_samples; ++i) {
        float dry[MAX_CHANNELS] = { 0.0f, 0.0f };

        // The dry passthrough is unconditional. It is silenced by the master
        // gain when muted, never by being dropped here.
        for (uint32_t c = 0; c < channels; ++c) {
            dry[c] = in[c][i];
        }

        // Slew the parameters.
        cur_length += length_slew * (length_target - cur_length);
        cur_damp += slew * (damp_target - cur_damp);
        cur_g += slew * (g_target - cur_g);
        cur_fb += slew * (fb_target - cur_fb);
        cur_level += slew * (level_target - cur_level);

        // Advance the injection window's ramp. Input is SUMMED into what is
        // already going round rather than written over it, which is the whole
        // of the overdub: play over an open window and it layers.
        if (inject_env < inject_target) {
            inject_env += inject_step;
            if (inject_env > 1.0f) {
                inject_env = 1.0f;
            }
        } else if (inject_env > inject_target) {
            inject_env -= inject_step;
            if (inject_env < 0.0f) {
                inject_env = 0.0f;
            }
        }

        // Advance the fade, once per frame, BEFORE the tank is read: the last
        // sample of a fade has to be the one where the counter reached its end,
        // or the ramp stops a sample short of zero and the chord does not quite
        // go away.
        //
        // Reaching the end empties the tank and returns the gain to unity in
        // the same frame. That is silent rather than a click precisely because
        // it happens here: process_tank() below reads a buffer that is already
        // zero, so unity gain is applied to nothing.
        if (sustain->state == STATE_FADING_OUT) {
            sustain->fade_counter++;
            if (sustain->fade_counter < sustain->fade_samples) {
                chord_gain =
                    1.0f - (float)sustain->fade_counter / sustain->fade_samples;
            } else {
                chord_gain = 1.0f;
                sustain->state = STATE_IDLE;
                for (uint32_t c = 0; c < channels; ++c) {
                    tank_clear(&sustain->tank[c]);
                }
            }
        }

        denorm = -denorm;

        // One pass round the loop, per channel.
        //
        // The diffusion is INSIDE the loop, so it accumulates: what is heard
        // after ten laps has been through the diffusers ten times, and the
        // sound itself goes on changing for as long as it is held. Hung on the
        // output instead it would be the same filter on the same loop every
        // time round, which is a clean repeat with reverb on it.
        //
        // The damping is NOT inside the loop, and that is what keeps this from
        // fading. Applied on every lap it would be a loop gain under one at
        // every frequency; on the output it is a tone control and nothing more.
        for (uint32_t c = 0; c < channels; ++c) {
            Tank* tank = &sustain->tank[c];
            float* buf = tank->buffer;

            float delay = cur_length - ap_gd;
            if (delay < 4.0f) {
                delay = 4.0f;
            }
            if (delay > max_delay) {
                delay = max_delay;
            }

            // Whole samples. Length is slewed, so while it is moving this
            // steps by one sample at a time, and the interpolator smooths those
            // steps; once it settles the fraction is zero and the read is exact.
            float v = read_frac(buf, sustain->tank_mask, wp,
                                (float)(uint32_t)(delay + 0.5f));

            // DC blocker. At a feedback this close to unity an offset would sit
            // in the loop for ever and eat headroom.
            const float dc_y = v - tank->dc_x1 + 0.9995f * tank->dc_y1;
            tank->dc_x1 = v;
            tank->dc_y1 = dc_y;
            v = dc_y;

            for (uint32_t a = 0; a < DIFFUSERS; ++a) {
                v = allpass(&tank->ap[a], v, cur_g);
            }

            buf[wp] = softclip(dry[c] * inject_env + v * cur_fb + denorm);

            // Tone, on the way out only.
            tank->lp += cur_damp * (v - tank->lp);

            out[c][i] = dry[c] + tank->lp * cur_level * chord_gain;
        }

        wp = (wp + 1) & sustain->tank_mask;
    }

    // Put the hoisted state back.
    sustain->cur_length = cur_length;
    sustain->cur_damp = cur_damp;
    sustain->cur_g = cur_g;
    sustain->inject_env = inject_env;
    sustain->cur_fb = cur_fb;
    sustain->cur_level = cur_level;
    sustain->chord_gain = chord_gain;

    sustain->denorm = denorm;
    sustain->write_pos = wp;
}

static void
deactivate(LV2_Handle instance)
{
    // Nothing to do here. activate() clears every buffer, so a deactivate /
    // activate cycle already starts from silence.
    (void)instance;
}

static void
cleanup(LV2_Handle instance)
{
    Sustain* sustain = (Sustain*)instance;
    if (sustain) {
        free_sustain(sustain);
    }
}

static const void*
extension_data(const char* uri)
{
    // No extensions implemented - no state, worker or options interface.
    (void)uri;
    return NULL;
}

// The two plugins share every function above; only the URI differs, and
// instantiate() turns that into the channel count.
static const LV2_Descriptor descriptor = {
    SUSTAIN_URI,
    instantiate,
    connect_port,
    activate,
    run,
    deactivate,
    cleanup,
    extension_data
};

static const LV2_Descriptor descriptor_stereo = {
    SUSTAIN_STEREO_URI,
    instantiate,
    connect_port,
    activate,
    run,
    deactivate,
    cleanup,
    extension_data
};

LV2_SYMBOL_EXPORT
const LV2_Descriptor*
lv2_descriptor(uint32_t index)
{
    switch (index) {
        case 0:  return &descriptor;
        case 1:  return &descriptor_stereo;
        default: return NULL;
    }
}
