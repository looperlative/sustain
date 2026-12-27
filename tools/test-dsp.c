// Copyright (C) 2026 Robert Amstadt
// SPDX-License-Identifier: GPL-3.0-only

// Offline checks for the Sustain DSP.
//
//     make test
//
// dlopens the native sustain.so and drives the real LV2 entry points, both
// plugins. Nothing here is built for or run on the device.
//
//     ./build-test/test-dsp ./sustain.so --wav DIR
//
// also renders a few seconds of held chord to DIR, which is the only way to
// judge the one thing none of the assertions below can: whether it actually
// SOUNDS seamless.
//
// WHAT THESE ARE GUARDING. Every check below stands for a failure that is
// silent at build time and only shows up as "the pedal sounds wrong":
//
//   * The tank advances once per FRAME, not per channel. Getting that wrong
//     halves the delay and plays a stereo capture back at double speed.
//   * The hold must neither die nor grow. Feedback a hair too low turns the
//     pedal back into a long delay; a hair too high and it runs away.
//   * The capture window has to be able to overlap itself. Holding Capture for
//     longer than Length must layer and settle, not clip and not truncate.
//   * Nothing may click: not opening the injection window, not closing it, and
//     not dragging Length across its range mid-chord. There is no loop seam to
//     check any more - there is no seam - so these look for OUTLIERS in the
//     sample-to-sample step instead, which is what a click actually is.
//   * A footswitch port that arrives HIGH at startup is not a press. mod-host
//     does exactly that after a restart, and read as an edge it strands the
//     pedal in its capture state, which sounds like a delay.
//   * Fade takes the held chord and NOTHING else. The dry must pass through it
//     at unity, and one press must be the whole gesture - the tank emptied and
//     the pedal back at idle, with no second press and nothing left to come
//     back round a Length later.
//   * Level 0 is bit-transparent, but the tank keeps running underneath.

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lv2/core/lv2.h>

#define MONO_URI   "http://looperlative.com/plugins/sustain"
#define STEREO_URI "http://looperlative.com/plugins/sustain_stereo"

#define RATE 48000.0
#define N    4800            /* 0.1 s per block */

static int failures = 0;

static void
check(int ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

static const LV2_Descriptor*
find(const LV2_Descriptor* (*get)(uint32_t), const char* uri)
{
    for (uint32_t i = 0; ; ++i) {
        const LV2_Descriptor* d = get(i);
        if (!d) return NULL;
        if (strcmp(d->URI, uri) == 0) return d;
    }
}

/* Controls are 0-6 on both plugins; audio starts at 7. */
static float capture_p, fade_p, fade_time_p, length_p, tone_p, level_p, smear_p;

static void
connect_controls(const LV2_Descriptor* d, LV2_Handle h)
{
    d->connect_port(h, 0, &capture_p);
    d->connect_port(h, 1, &fade_p);
    d->connect_port(h, 2, &fade_time_p);
    d->connect_port(h, 3, &length_p);
    d->connect_port(h, 4, &tone_p);
    d->connect_port(h, 5, &level_p);
    d->connect_port(h, 6, &smear_p);
}

static void
defaults(void)
{
    capture_p = fade_p = 0.0f;
    fade_time_p = 1.0f;
    length_p = 0.8f;
    tone_p = 50.0f;
    level_p = 80.0f;
    smear_p = 55.0f;
}

/* A mono rig, which is all most of these checks need. */
typedef struct {
    const LV2_Descriptor* d;
    LV2_Handle h;
    float* in;
    float* out;
    double phase;             /* carried across blocks, so a tone is continuous */
} Rig;

/* An un-primed rig: no run() has happened yet, so the plugin has not seen its
   control ports at all. Only the startup-trigger check wants this. */
static Rig
rig_make(const LV2_Descriptor* d)
{
    Rig r = { d, NULL, calloc(N, sizeof(float)), calloc(N, sizeof(float)), 0.0 };
    r.h = d->instantiate(d, RATE, "", NULL);
    connect_controls(d, r.h);
    d->connect_port(r.h, 7, r.in);
    d->connect_port(r.h, 8, r.out);
    d->activate(r.h);
    defaults();
    return r;
}

/* The usual rig. The zero-length run() is the plugin's first block, which is
   where it takes its baseline reading of the footswitch ports - a trigger port
   is not assumed to arrive released, because on the device it does not. On
   hardware run() has been going for a long time before anyone presses anything;
   priming here is what makes these checks resemble that rather than delivering
   their first press in the plugin's very first block. */
static Rig
rig_new(const LV2_Descriptor* d)
{
    Rig r = rig_make(d);
    r.d->run(r.h, 0);
    return r;
}

static void
rig_free(Rig* r)
{
    r->d->cleanup(r->h);
    free(r->in);
    free(r->out);
}

static void fill(float* b, float v) { for (int i = 0; i < N; ++i) b[i] = v; }

static void
fill_sine(Rig* r, double freq, float amp)
{
    const double step = 2.0 * M_PI * freq / RATE;
    for (int i = 0; i < N; ++i) {
        r->in[i] = amp * (float)sin(r->phase);
        r->phase += step;
    }
}

static float peak(const float* b, int n)
{
    float p = 0.0f;
    for (int i = 0; i < n; ++i) if (fabsf(b[i]) > p) p = fabsf(b[i]);
    return p;
}

static float rms(const float* b, int n)
{
    double s = 0.0;
    for (int i = 0; i < n; ++i) s += (double)b[i] * b[i];
    return (float)sqrt(s / n);
}

static float mean(const float* b, int n)
{
    double s = 0.0;
    for (int i = 0; i < n; ++i) s += b[i];
    return (float)(s / n);
}

static int
all_finite(const float* b, int n)
{
    for (int i = 0; i < n; ++i) if (!isfinite(b[i])) return 0;
    return 1;
}

/* Magnitude of one frequency, by Goertzel. Used to ask which parts of a long
   capture are still in the tank, which is not something an RMS can answer. */
static float
mag_at(const float* b, int n, double freq)
{
    const double w = 2.0 * M_PI * freq / RATE;
    const double coeff = 2.0 * cos(w);
    double s1 = 0.0, s2 = 0.0;
    for (int i = 0; i < n; ++i) {
        const double s0 = b[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return (float)(2.0 * sqrt(s1 * s1 + s2 * s2 - coeff * s1 * s2) / n);
}

static int cmpf(const void* a, const void* b)
{
    const float x = *(const float*)a, y = *(const float*)b;
    return (x > y) - (x < y);
}

/* A click is a LONE enormous sample-to-sample step, so what identifies one is
   not the size of the largest step but how far it stands out from the rest.
   This returns max_step / 99.9th-percentile-step, which is about 1 for any
   continuous signal however steep, and blows up the moment a discontinuity is
   spliced into it. It needs no reference to the source material, which is what
   makes it usable across a detuned, diffused, self-overlapped signal that no
   longer resembles anything that went in. */
static float
step_outlier(const float* b, int n)
{
    float* s = malloc((n - 1) * sizeof(float));
    for (int i = 1; i < n; ++i) s[i - 1] = fabsf(b[i] - b[i - 1]);
    qsort(s, n - 1, sizeof(float), cmpf);

    const float p999 = s[(int)((n - 2) * 0.999)];
    const float mx = s[n - 2];
    free(s);

    /* A silent or constant stretch has no steps to compare against. */
    return (p999 > 1e-9f) ? mx / p999 : 1.0f;
}

/* Run `blocks` blocks of the current input, optionally collecting the output.
   `dst` must hold blocks * N floats when non-NULL. */
static void
run_blocks(Rig* r, int blocks, float* dst)
{
    for (int b = 0; b < blocks; ++b) {
        memset(r->out, 0, N * sizeof(float));
        r->d->run(r->h, N);
        if (dst) memcpy(dst + (size_t)b * N, r->out, N * sizeof(float));
    }
}

/* Open the injection window, hold it for `blocks` blocks, close it.
   The zero-length run()s are how a control-port edge is delivered without
   advancing time - mod-ui's trigger pulse arrives the same way. */
static void
capture_for(Rig* r, int blocks, float* dst)
{
    capture_p = 1.0f; r->d->run(r->h, 0);
    capture_p = 0.0f;
    run_blocks(r, blocks, dst);
    capture_p = 1.0f; r->d->run(r->h, 0);
    capture_p = 0.0f;
}

/* --- trigger ports that arrive already high ------------------------------ */

/* mod-host hands both footswitch ports to the first run() after a restart
   sitting at 1.0. Read as a rising edge, the Capture one drops the pedal into
   its capture state before a note has been played and leaves it there, which
   sounds like a delay - everything played repeats at the capture feedback and
   dies away. Nothing may be triggered by a port that was never seen low. */
static void
test_high_at_startup_is_not_a_press(const LV2_Descriptor* d)
{
    Rig r = rig_make(d);                /* deliberately NOT primed */
    capture_p = 1.0f;                   /* both switches high before run() */
    fade_p = 1.0f;

    /* A burst, then silence, for well over a tank length. If that first block
       was taken as a press, the burst is injected and comes back round. */
    float* got = malloc((size_t)30 * N * sizeof(float));
    for (int b = 0; b < 30; ++b) {
        if (b == 1) { capture_p = 0.0f; fade_p = 0.0f; }
        for (int i = 0; i < N; ++i) r.in[i] = (b == 0) ? 0.5f * sinf(i * 0.03f) : 0.0f;
        memset(r.out, 0, N * sizeof(float));
        r.d->run(r.h, N);
        memcpy(got + (size_t)b * N, r.out, N * sizeof(float));
    }

    const float after = peak(got + N, 29 * N);
    check(after < 1e-6f, "a footswitch already high at startup is not a press");
    if (after >= 1e-6f)
        printf("        something came back at %.6f after the burst\n", after);

    /* ...and a real press still works afterwards, so this is not just a dead
       switch. The port has been low for 29 blocks by now. */
    fill_sine(&r, 220.0, 0.5f);
    capture_for(&r, 10, NULL);
    fill(r.in, 0.0f);
    run_blocks(&r, 20, NULL);
    check(rms(r.out, N) > 0.01f, "a genuine press after it still captures");

    free(got);
    rig_free(&r);
}

/* --- the dry path ------------------------------------------------------ */

static void
test_dry_passes_through(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    fill(r.in, 0.25f);
    run_blocks(&r, 5, NULL);

    int ok = 1;
    for (int i = 0; i < N; ++i) if (fabsf(r.out[i] - 0.25f) > 1e-6f) { ok = 0; break; }
    check(ok, "idle passes the dry through untouched");
    rig_free(&r);
}

static void
test_dry_plays_over_the_chord(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    fill_sine(&r, 220.0, 0.5f);
    capture_for(&r, 10, NULL);          /* 1 s of a tone into the tank */

    fill(r.in, 0.25f);                  /* now play something else over it */
    run_blocks(&r, 20, NULL);

    /* The tank is DC-blocked, so it contributes no offset: the mean of the
       output is the dry alone, and anything above that mean is the chord. */
    check(fabsf(mean(r.out, N) - 0.25f) < 0.01f,
          "the dry sits at unity under the held chord");
    check(rms(r.out, N) > 0.26f,
          "the held chord is audible under the dry");
    rig_free(&r);
}

static void
test_level_zero_is_dry_only(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    fill_sine(&r, 220.0, 0.5f);
    capture_for(&r, 10, NULL);

    level_p = 0.0f;
    fill(r.in, 0.25f);
    run_blocks(&r, 10, NULL);           /* well past the Level slew */

    int ok = 1;
    for (int i = 0; i < N; ++i) if (fabsf(r.out[i] - 0.25f) > 1e-6f) { ok = 0; break; }
    check(ok, "Level 0 is the dry alone, bit for bit");

    /* ...but the tank must keep running underneath, or turning Level back up
       would burst a block of stale audio. */
    level_p = 80.0f;
    run_blocks(&r, 2, NULL);
    check(step_outlier(r.out, N) < 6.0f,
          "Level 0 keeps the tank running rather than freezing it");
    rig_free(&r);
}

/* --- the hold ----------------------------------------------------------- */

/* The whole point of the pedal. Feedback a hair under unity and it is a long
   delay; a hair over and it runs away. Tone is opened up so the damping is not
   what is being measured. */
static void
test_hold_is_indefinite(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    tone_p = 100.0f;
    level_p = 100.0f;
    fill_sine(&r, 220.0, 0.5f);
    capture_for(&r, 10, NULL);

    fill(r.in, 0.0f);                   /* silent dry, so this is the loop alone */

    /* Averaged over half a minute at each end, and taken from ten seconds in.
       Two things would otherwise be mistaken for drift: the diffusion tank
       fills from empty over its own decay time, which is the sound arriving
       rather than changing; and the wash slowly decorrelates from the loop it
       came from, so the two stop partly cancelling and the sum wanders by
       around a dB over tens of seconds before settling. Neither is a trend -
       measured out to two and a half minutes it comes back - but a pair of
       one-second snapshots lands wherever the wander happens to be. */
    run_blocks(&r, 100, NULL);          /* ten seconds of settling */

    float* win = malloc((size_t)10 * N * sizeof(float));
    double acc = 0.0;
    for (int k = 0; k < 30; ++k) {      /* thirty seconds */
        run_blocks(&r, 10, win);
        acc += rms(win, 10 * N);
    }
    const float early = (float)(acc / 30.0);

    run_blocks(&r, 300, NULL);          /* thirty seconds later */

    acc = 0.0;
    for (int k = 0; k < 30; ++k) {
        run_blocks(&r, 10, win);
        acc += rms(win, 10 * N);
    }
    const float late = (float)(acc / 30.0);
    free(win);

    const float ratio = late / early;
    check(ratio > 0.85f && ratio < 1.15f,
          "the chord holds over minutes without dying or growing");
    if (!(ratio > 0.85f && ratio < 1.15f))
        printf("        RMS went %.4f -> %.4f (%.3fx)\n", early, late, ratio);
    rig_free(&r);
}

/* Overdubbing layers. The window stays open, input is summed into what is
   already going round, and both notes played into it are still there when it
   closes - which is what "I should be able to accumulate more audio" means when
   you write it as an assertion. Before this the recorder overwrote, so only the
   last Length survived. */
static void
test_overdub_layers(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    length_p = 0.8f;
    level_p = 100.0f;
    tone_p = 100.0f;
    smear_p = 0.0f;

    capture_p = 1.0f; r.d->run(r.h, 0);
    capture_p = 0.0f;
    for (int b = 0; b < 15; ++b) { fill_sine(&r, 220.0, 0.5f); run_blocks(&r, 1, NULL); }
    r.phase = 0.0;
    for (int b = 0; b < 15; ++b) { fill_sine(&r, 330.0, 0.5f); run_blocks(&r, 1, NULL); }
    capture_p = 1.0f; r.d->run(r.h, 0);
    capture_p = 0.0f;

    fill(r.in, 0.0f);
    run_blocks(&r, 20, NULL);

    const float first = mag_at(r.out, N, 220.0);
    const float second = mag_at(r.out, N, 330.0);
    const float floor_ = mag_at(r.out, N, 777.0);   /* never played */

    check(first > floor_ * 8.0f,
          "overdubbing layers - the first note is still there at the close");
    if (!(first > floor_ * 8.0f))
        printf("        220 Hz %.5f, 330 Hz %.5f, unplayed 777 Hz %.5f\n",
               first, second, floor_);
    rig_free(&r);
}

/* The loop is audible WHILE it is being recorded, from the first press. It has
   to be: you are overdubbing onto it, and you cannot overdub onto something you
   cannot hear. Before this the loop was gated off until the second press. */
static void
test_loop_is_audible_while_recording(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    length_p = 0.4f;
    level_p = 100.0f;
    smear_p = 0.0f;

    capture_p = 1.0f; r.d->run(r.h, 0);
    capture_p = 0.0f;

    /* Play for one lap, then go quiet and listen - still inside the window,
       with Capture never pressed a second time. */
    for (int b = 0; b < 5; ++b) { fill_sine(&r, 220.0, 0.5f); run_blocks(&r, 1, NULL); }
    fill(r.in, 0.0f);
    run_blocks(&r, 3, NULL);

    const float heard = rms(r.out, N);
    check(heard > 0.01f,
          "the loop is audible while recording, before the second press");
    if (!(heard > 0.01f))
        printf("        output was %.5f with the window still open\n", heard);
    rig_free(&r);
}

static void
test_overlap_does_not_run_away(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    length_p = 0.2f;                    /* shortest tank: fifty times round */
    level_p = 100.0f;

    float* got = malloc((size_t)100 * N * sizeof(float));

    capture_p = 1.0f; r.d->run(r.h, 0);
    capture_p = 0.0f;
    for (int b = 0; b < 100; ++b) {     /* 10 s of full-scale input */
        fill_sine(&r, 220.0, 1.0f);
        memset(r.out, 0, N * sizeof(float));
        r.d->run(r.h, N);
        memcpy(got + (size_t)b * N, r.out, N * sizeof(float));
    }
    capture_p = 1.0f; r.d->run(r.h, 0);
    capture_p = 0.0f;

    /* The softclip holds the tank's own write to +-1 and the dry passes at
       unity, so a bounded result is around 2. The diffusers sit AFTER the tap,
       and a cascade of them is only unity in magnitude across a whole spectrum:
       fed the harmonically rich output of a limiter that is working hard, four
       in series can transiently overshoot well past their input. So the ceiling
       is some way above 2, and this is deliberately a loose bound - what it
       rules out is a RUNAWAY, which would not be 2.8, it would be 20 or an
       infinity. The tight statement about levels is test_hold_is_indefinite. */
    const float p = peak(got, 100 * N);
    check(all_finite(got, 100 * N), "a 10 s full-scale capture stays finite");
    check(p < 4.0f, "a 10 s full-scale capture stays bounded");
    if (p >= 4.0f) printf("        peaked at %.4f\n", p);

    free(got);
    rig_free(&r);
}

/* --- continuity --------------------------------------------------------- */

/* Nothing may crack: not the moment the capture closes, and not at any point
   in the minutes of holding that follow.

   This is the check that was missing when the smear was built by rewriting the
   loop once per lap. That rewrite has a start and an end, and where they meet
   is a join between material written a whole lap apart - a step, at a fixed
   point in the loop, heard once round, and GROWING, because every lap adds the
   difference again. It measured 83x the material's own largest step. The old
   version of this check ran a single block past the close and never reached the
   laps where it happened, which is why it passed while the pedal crackled.

   So: run it long, and run it at settings across the whole Smear range, since
   how hard the smear works is exactly what sets how big such a step would be. */
static void
test_nothing_cracks(const LV2_Descriptor* d)
{
    static const float smears[] = { 0.0f, 55.0f, 100.0f };

    for (size_t k = 0; k < sizeof(smears) / sizeof(smears[0]); ++k) {
        Rig r = rig_new(d);
        level_p = 100.0f;
        smear_p = smears[k];

        const int blocks = 130;             /* 13 s, about sixteen laps */
        float* got = malloc((size_t)blocks * N * sizeof(float));

        /* A block of dry first, so the press is inside the measured stretch
           rather than at its edge. */
        fill_sine(&r, 220.0, 0.5f);
        run_blocks(&r, 1, got);

        capture_p = 1.0f; r.d->run(r.h, 0);
        capture_p = 0.0f;
        for (int b = 1; b < 21; ++b) {
            fill_sine(&r, 220.0, 0.5f);
            memset(r.out, 0, N * sizeof(float));
            r.d->run(r.h, N);
            memcpy(got + (size_t)b * N, r.out, N * sizeof(float));
        }
        capture_p = 1.0f; r.d->run(r.h, 0);
        capture_p = 0.0f;

        fill(r.in, 0.0f);
        run_blocks(&r, blocks - 21, got + (size_t)21 * N);

        const float o = step_outlier(got, blocks * N);
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "nothing cracks across the close and sixteen laps at Smear %.0f",
                 (double)smears[k]);
        check(o < 6.0f, msg);
        if (o >= 6.0f)
            printf("        largest step was %.1fx the 99.9th percentile\n", o);

        free(got);
        rig_free(&r);
    }
}

/* The output is a continuously circulating delay line, not a buffer replayed
   from index 0, so there must be no discontinuity anywhere in a long hold -
   not once per Length, not ever. */
static void
test_hold_has_no_seam(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    level_p = 100.0f;
    /* Smear 0, where the loop is played back verbatim. That is the setting
       this check is about: it is the JOIN that has to be continuous. With the
       smear up the loop is a dense wash whose own steep edges are the signal,
       not a defect, and an outlier test cannot tell the two apart. */
    smear_p = 0.0f;
    fill_sine(&r, 220.0, 0.5f);
    capture_for(&r, 10, NULL);

    fill(r.in, 0.0f);
    run_blocks(&r, 20, NULL);           /* settle */

    float* got = malloc((size_t)100 * N * sizeof(float));
    run_blocks(&r, 100, got);           /* 10 s, a dozen times round the tank */

    const float o = step_outlier(got, 100 * N);
    check(o < 6.0f, "10 s of hold is continuous everywhere - there is no seam");
    if (o >= 6.0f) printf("        largest step was %.1fx the 99.9th percentile\n", o);

    free(got);
    rig_free(&r);
}

/* Length has to glide. The knob is moved in real drag-sized jumps: a slow ramp
   moves the read pointer only a sample or two per block, which the interpolated
   read smooths whether or not the length is slewed. */
static void
test_length_sweep_is_smooth(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    level_p = 100.0f;
    length_p = 0.2f;
    fill_sine(&r, 220.0, 0.5f);
    capture_for(&r, 10, NULL);

    fill(r.in, 0.0f);
    run_blocks(&r, 10, NULL);

    float* got = malloc((size_t)18 * N * sizeof(float));
    for (int b = 0; b < 18; ++b) {      /* 0.2 s -> 2.0 s in 0.1 s jumps */
        length_p = 0.2f + 0.1f * b;
        memset(r.out, 0, N * sizeof(float));
        r.d->run(r.h, N);
        memcpy(got + (size_t)b * N, r.out, N * sizeof(float));
    }

    const float o = step_outlier(got, 18 * N);
    check(o < 6.0f, "dragging Length glides rather than stepping");
    if (o >= 6.0f) printf("        largest step was %.1fx the 99.9th percentile\n", o);

    free(got);
    rig_free(&r);
}

/* --- the tank's own delay ------------------------------------------------ */

/* Where the loop comes back round is the direct test that the read position
   advances once per FRAME. If it advanced once per channel the loop would come
   back at half the time, which on the stereo plugin is the double-speed bug.
   Smear is at 0 so the loop is played verbatim and the burst is a single peak. */
static double
measure_echo_seconds(const LV2_Descriptor* d, int channels)
{
    LV2_Handle h = d->instantiate(d, RATE, "", NULL);
    float* in[2];
    float* out[2];
    for (int c = 0; c < channels; ++c) {
        in[c] = calloc(N, sizeof(float));
        out[c] = calloc(N, sizeof(float));
    }
    connect_controls(d, h);
    for (int c = 0; c < channels; ++c) d->connect_port(h, 7 + c, in[c]);
    for (int c = 0; c < channels; ++c) d->connect_port(h, 7 + channels + c, out[c]);
    d->activate(h);

    defaults();
    length_p = 1.0f;
    tone_p = 100.0f;
    level_p = 100.0f;
    smear_p = 0.0f;

    d->run(h, 0);                       /* baseline block, as on hardware */

    /* A 50 ms burst - long enough to clear the 15 ms injection ramp. */
    capture_p = 1.0f; d->run(h, 0);
    capture_p = 0.0f;
    for (int c = 0; c < channels; ++c) {
        for (int i = 0; i < N; ++i) in[c][i] = (i < 2400) ? 0.5f * sinf(i * 0.05f) : 0.0f;
    }
    d->run(h, N);
    capture_p = 1.0f; d->run(h, 0);
    capture_p = 0.0f;

    for (int c = 0; c < channels; ++c) memset(in[c], 0, N * sizeof(float));

    /* Measure the SPACING of successive passes, not when the first one
       arrives. The burst has a width and the block it was played in has an
       offset, and neither is the round trip; the gap between one pass and the
       next is, and it does not care where the clock started. */
    const int win = (int)(RATE * 0.005);
    const int nwin = 30 * N / win;
    float* env = calloc((size_t)nwin, sizeof(float));
    for (int b = 0; b < 30; ++b) {
        for (int c = 0; c < channels; ++c) memset(out[c], 0, N * sizeof(float));
        d->run(h, N);
        for (int i = 0; i + win <= N; i += win) {
            env[(b * N + i) / win] = peak(out[0] + i, win);
        }
    }

    int first = 0;
    for (int k = 0; k < nwin; ++k) if (env[k] > env[first]) first = k;

    /* The next pass, far enough away not to be the same one twice. */
    const int guard = (int)(RATE * 0.3) / win;
    int second = -1;
    for (int k = first + guard; k < nwin; ++k) {
        if (second < 0 || env[k] > env[second]) second = k;
    }

    const double best_t =
        (second > first) ? (second - first) * (double)win / RATE : -1.0;
    free(env);

    d->cleanup(h);
    for (int c = 0; c < channels; ++c) { free(in[c]); free(out[c]); }
    return best_t;
}

static void
test_tank_delay(const LV2_Descriptor* mono, const LV2_Descriptor* stereo)
{
    /* The round trip is Length, less the fixed allowance the delay line makes
       for the diffusers, plus what they actually delay by at this Smear. At
       Smear 0 an allpass is a plain delay of its own length, so that is
       Length - 1.9 * D + D with D the diffusers' combined 96 ms. The point of
       the check is not the exact figure but that it is nowhere near half of it,
       which is what a position advancing once per channel would give. */
    const double D = 0.0137 + 0.0191 + 0.0273 + 0.0359;
    const double want = 1.0 - 0.9 * D;

    const double m = measure_echo_seconds(mono, 1);
    check(fabs(m - want) < 0.08,
          "the mono loop comes back round at Length");
    if (fabs(m - want) >= 0.08)
        printf("        echo at %.3f s, wanted %.3f s (half would be %.3f)\n",
               m, want, want / 2);

    const double s = measure_echo_seconds(stereo, 2);
    check(fabs(s - want) < 0.08,
          "the stereo loop advances once per frame, not once per channel");
    if (fabs(s - want) >= 0.08)
        printf("        echo at %.3f s, wanted %.3f s (half would be %.3f)\n",
               s, want, want / 2);
}

/* Smear must change the held audio, not decorate it.
 *
 * Measured as how much the output's envelope still resembles itself one round
 * trip later: a loop that just repeats correlates strongly with itself at that
 * lag, and material that is being diffused further on every pass does not. With
 * the diffusion hung on the OUTPUT this number does not move at all, however
 * high Smear goes, because the same filter on the same loop every time round is
 * still the same thing every time round - which is exactly the "I'm not hearing
 * the smear" report, in a number.
 */
static float
lap_correlation(const LV2_Descriptor* d, float smear, float length)
{
    Rig r = rig_new(d);
    length_p = length;
    level_p = 100.0f;
    tone_p = 100.0f;
    smear_p = smear;

    /* Two seconds of chord into an open window, then hold. */
    static const double chord[3] = { 146.83, 220.00, 293.66 };
    double ph[3] = { 0, 0, 0 };
    capture_p = 1.0f; r.d->run(r.h, 0);
    capture_p = 0.0f;
    for (int b = 0; b < 20; ++b) {
        for (int i = 0; i < N; ++i) {
            double v = 0.0;
            for (int k = 0; k < 3; ++k) {
                v += 0.22 * sin(ph[k]);
                ph[k] += 2.0 * M_PI * chord[k] / RATE;
            }
            r.in[i] = (float)v;
        }
        run_blocks(&r, 1, NULL);
    }
    capture_p = 1.0f; r.d->run(r.h, 0);
    capture_p = 0.0f;

    fill(r.in, 0.0f);
    run_blocks(&r, 100, NULL);           /* settle */

    /* Envelope in 50 ms windows over 20 s. */
    const int win = N / 2;
    const int nw = 400;
    float* env = calloc((size_t)nw, sizeof(float));
    for (int k = 0; k < nw; ++k) {
        if ((k % 2) == 0) run_blocks(&r, 1, NULL);
        env[k] = rms(r.out + (k % 2) * win, win);
    }

    /* Correlate at the round trip, which is not Length: the delay line makes a
       fixed allowance for the diffusers and they then delay by more or less
       than that depending on Smear. Search a narrow window around the computed
       figure rather than trusting it exactly - and narrow on purpose, because a
       held chord's envelope correlates with itself at its own beat periods too,
       and a search wide enough to find those answers a different question. */
    const double D = (0.0137 + 0.0191 + 0.0273 + 0.0359) * RATE;
    const double g = 0.62 * pow(smear * 0.01, 0.35);
    const double round_trip = length * RATE - 1.9 * D + D * (1.0 + g) / (1.0 - g);
    const int centre = (int)(round_trip / win);

    double m = 0.0;
    for (int k = 0; k < nw; ++k) m += env[k];
    m /= nw;
    double v0 = 0.0;
    for (int k = 0; k < nw; ++k) v0 += (env[k] - m) * (env[k] - m);

    double best = -1.0;
    for (int lag = centre - 1; lag <= centre + 1; ++lag) {
        if (lag < 1 || lag >= nw / 2) continue;
        double cc = 0.0;
        for (int k = 0; k + lag < nw; ++k) cc += (env[k] - m) * (env[k + lag] - m);
        cc /= (v0 > 1e-12) ? v0 : 1.0;
        if (cc > best) best = cc;
    }

    free(env);
    rig_free(&r);
    return (float)best;
}

static void
test_smear_changes_the_held_audio(const LV2_Descriptor* d)
{
    const float dry_loop = lap_correlation(d, 0.0f, 0.8f);
    const float smeared = lap_correlation(d, 90.0f, 0.8f);

    check(dry_loop > 0.45f,
          "at Smear 0 the loop repeats, and measures as repeating");
    if (!(dry_loop > 0.45f))
        printf("        lap correlation was %.2f, expected it high\n", dry_loop);

    check(smeared < dry_loop - 0.25f,
          "Smear changes the held audio itself, not just what sits on top");
    if (!(smeared < dry_loop - 0.25f))
        printf("        lap correlation %.2f at Smear 0 -> %.2f at Smear 90\n",
               dry_loop, smeared);
}

/* --- Fade, which takes the chord and nothing else ------------------------ */

static void
test_fade_takes_only_the_chord(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    fade_time_p = 0.1f;                 /* 4800 samples: exactly one buffer */
    level_p = 100.0f;
    fill_sine(&r, 220.0, 0.5f);
    capture_for(&r, 10, NULL);

    fill(r.in, 0.25f);                  /* a steady dry, so any dip in it shows */
    run_blocks(&r, 20, NULL);
    float* hw = malloc((size_t)10 * N * sizeof(float));
    run_blocks(&r, 10, hw);
    const float held = rms(hw, 10 * N);
    free(hw);

    fade_p = 1.0f; r.d->run(r.h, 0);
    fade_p = 0.0f;
    run_blocks(&r, 1, NULL);            /* the whole ramp */

    /* The dry is never touched by a fade. It has to still be sitting at unity
       on the very last sample of the ramp, where a fade that multiplied the sum
       would have taken it to zero along with the chord. */
    check(fabsf(r.out[N - 1] - 0.25f) < 1e-6f,
          "the dry is untouched at the end of the fade");
    if (fabsf(r.out[N - 1] - 0.25f) >= 1e-6f)
        printf("        last sample was %.6f, wanted 0.250000\n", r.out[N - 1]);

    /* One press is the whole gesture. No second press, no silent state: the
       chord is gone and the dry alone is left. */
    run_blocks(&r, 1, NULL);
    int dry_only = 1;
    for (int i = 0; i < N; ++i)
        if (fabsf(r.out[i] - 0.25f) > 1e-6f) { dry_only = 0; break; }
    check(dry_only, "one press is enough - the chord is gone and the dry remains");

    /* And it stays gone. The tank is emptied at the end of the ramp, so there
       is nothing circulating to come back a Length later. */
    run_blocks(&r, 30, NULL);
    int stays_gone = 1;
    for (int i = 0; i < N; ++i)
        if (fabsf(r.out[i] - 0.25f) > 1e-6f) { stays_gone = 0; break; }
    check(stays_gone, "the faded chord does not come back round");

    /* The pedal is at idle, not stuck: Capture works straight away. */
    fill_sine(&r, 330.0, 0.5f);
    capture_for(&r, 12, NULL);
    fill(r.in, 0.0f);
    run_blocks(&r, 20, NULL);
    float* win = malloc((size_t)10 * N * sizeof(float));
    run_blocks(&r, 10, win);
    const float again = rms(win, 10 * N);
    free(win);
    check(again > held * 0.2f, "Capture works immediately after a fade");
    if (!(again > held * 0.2f))
        printf("        held %.4f before the fade, %.4f after\n", held, again);

    /* ...and the new chord is the new one, not the remains of the old. */
    check(mag_at(r.out, N, 330.0) > mag_at(r.out, N, 220.0) * 4.0f,
          "the tank was emptied - the new capture is not layered on the old");
    rig_free(&r);
}

/* The claim above, made exactly. With a chord in the tank the output during a
   fade is dry plus a shrinking chord, and the chord's own local mean is not
   zero, so it can only be measured to within the chord. Capturing SILENCE
   leaves the tank empty and the state sustaining regardless, and then every
   single sample of the ramp has to be the dry untouched - which is what "do not
   fade the dry" means, and what multiplying the sum would break.

   The recording has to be long enough to BE a loop - a capture always lasts at
   least Length plus the crossfade, however early the second press comes - or
   the close lands after the dry has been turned up and records that instead. */
static void
test_fade_never_touches_the_dry(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    fade_time_p = 1.0f;
    level_p = 100.0f;

    fill(r.in, 0.0f);
    capture_for(&r, 12, NULL);          /* a silent loop, but sustaining */
    run_blocks(&r, 2, NULL);            /* let the capture actually close */

    fill(r.in, 0.25f);
    fade_p = 1.0f; r.d->run(r.h, 0);
    fade_p = 0.0f;

    float* got = malloc((size_t)15 * N * sizeof(float));
    run_blocks(&r, 15, got);            /* the 1 s ramp and half a second past */

    float worst = 0.0f;
    for (int i = 0; i < 15 * N; ++i) {
        const float e = fabsf(got[i] - 0.25f);
        if (e > worst) worst = e;
    }
    check(worst < 1e-6f, "the fade never touches the dry, sample for sample");
    if (worst >= 1e-6f) printf("        worst sample was %.6f off 0.250000\n", worst);

    free(got);
    rig_free(&r);
}

/* A long fade has to be smooth over its whole length, and the return to idle at
   the end of it - where the tank is emptied and the gain jumps back to unity -
   must not click. That moment is silent only because the buffer it lands on is
   already zero, which is easy to get wrong by reordering two lines. */
static void
test_fade_is_smooth_and_ends_clean(const LV2_Descriptor* d)
{
    Rig r = rig_new(d);
    fade_time_p = 2.0f;
    level_p = 100.0f;
    fill_sine(&r, 220.0, 0.5f);
    capture_for(&r, 10, NULL);

    fill(r.in, 0.0f);                   /* silent dry: the chord alone */
    run_blocks(&r, 20, NULL);

    fade_p = 1.0f; r.d->run(r.h, 0);
    fade_p = 0.0f;

    float* got = malloc((size_t)30 * N * sizeof(float));
    run_blocks(&r, 30, got);            /* 3 s: the 2 s ramp and a second past it */

    const float o = step_outlier(got, 30 * N);
    check(o < 6.0f, "the fade and the return to idle after it do not click");
    if (o >= 6.0f) printf("        largest step was %.1fx the 99.9th percentile\n", o);

    check(peak(got + (size_t)25 * N, N) < 1e-6f,
          "the chord is at exactly zero once Fade Time has elapsed");

    free(got);
    rig_free(&r);
}

/* --- stability at the ends of the knobs ---------------------------------- */

static void
test_extremes_are_stable(const LV2_Descriptor* d)
{
    static const struct { float tone, smear, length; const char* what; } corners[] = {
        {   0.0f,   0.0f, 0.2f, "Tone 0 / Smear 0 / shortest tank" },
        { 100.0f, 100.0f, 0.2f, "Tone 100 / Smear 100 / shortest tank" },
        { 100.0f, 100.0f, 2.0f, "Tone 100 / Smear 100 / longest tank" },
        {   0.0f, 100.0f, 2.0f, "Tone 0 / Smear 100 / longest tank" },
    };

    for (size_t k = 0; k < sizeof(corners) / sizeof(corners[0]); ++k) {
        Rig r = rig_new(d);
        tone_p = corners[k].tone;
        smear_p = corners[k].smear;
        length_p = corners[k].length;
        level_p = 100.0f;

        fill_sine(&r, 220.0, 0.9f);
        capture_for(&r, 20, NULL);

        fill(r.in, 0.0f);
        run_blocks(&r, 300, NULL);      /* 30 s of hold */

        char msg[128];
        snprintf(msg, sizeof(msg), "%s holds without blowing up", corners[k].what);
        check(all_finite(r.out, N) && peak(r.out, N) < 2.05f, msg);
        if (!(all_finite(r.out, N) && peak(r.out, N) < 2.05f))
            printf("        peaked at %.4f\n", peak(r.out, N));
        rig_free(&r);
    }
}

/* --- stereo -------------------------------------------------------------- */

static void
test_stereo(const LV2_Descriptor* d)
{
    LV2_Handle h = d->instantiate(d, RATE, "", NULL);
    float *inL = calloc(N, sizeof(float)), *inR = calloc(N, sizeof(float));
    float *outL = calloc(N, sizeof(float)), *outR = calloc(N, sizeof(float));

    connect_controls(d, h);
    d->connect_port(h, 7, inL);
    d->connect_port(h, 8, inR);
    d->connect_port(h, 9, outL);
    d->connect_port(h, 10, outR);
    d->activate(h);

    defaults();
    level_p = 100.0f;

    d->run(h, 0);                       /* baseline block, as on hardware */

    /* The SAME signal on both sides, so anything that separates the two
       channels afterwards came from the tank rather than from the source.
       Noise rather than a tone: the two sides run different diffuser lengths
       and different detune rates, so a single sine lands on a different point
       of each side's comb and the levels can legitimately differ by 6 dB or
       more. Broadband material averages that out, which is what makes a level
       comparison mean anything. */
    capture_p = 1.0f; d->run(h, 0);
    capture_p = 0.0f;
    unsigned seed = 12345u;
    for (int b = 0; b < 10; ++b) {
        for (int i = 0; i < N; ++i) {
            seed = seed * 1103515245u + 12345u;
            inL[i] = inR[i] = 0.5f * ((float)((seed >> 16) & 0x7fff) / 16384.0f - 1.0f);
        }
        d->run(h, N);
    }
    capture_p = 1.0f; d->run(h, 0);
    capture_p = 0.0f;

    memset(inL, 0, N * sizeof(float));
    memset(inR, 0, N * sizeof(float));
    for (int b = 0; b < 20; ++b) {
        memset(outL, 0, N * sizeof(float));
        memset(outR, 0, N * sizeof(float));
        d->run(h, N);
    }

    int distinct = 0;
    for (int i = 0; i < N; ++i) if (fabsf(outL[i] - outR[i]) > 1e-3f) { distinct = 1; break; }
    check(distinct, "a centred capture does not collapse the held chord to the centre");

    const float lr = rms(outL, N), rr = rms(outR, N);
    const float bal = (lr > rr) ? lr / rr : rr / lr;
    const int balanced = lr > 0.01f && rr > 0.01f && bal < 1.5f;
    check(balanced, "both stereo sides hold at comparable level");
    if (!balanced) printf("        L %.4f, R %.4f (%.2fx apart)\n", lr, rr, bal);

    d->cleanup(h);
    free(inL); free(inR); free(outL); free(outR);
}

/* --- optional listening render ------------------------------------------- */

static void
write_wav(const char* path, const float* l, const float* r, int frames)
{
    FILE* f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); return; }

    const int ch = r ? 2 : 1;
    const int data = frames * ch * 2;
    const int rate = (int)RATE;
    const int byte_rate = rate * ch * 2;
    const short block_align = (short)(ch * 2);
    const int riff = 36 + data;
    const int fmt_size = 16;
    const short fmt_tag = 1, chans = (short)ch, bits = 16;

    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); fwrite(&fmt_size, 4, 1, f);
    fwrite(&fmt_tag, 2, 1, f); fwrite(&chans, 2, 1, f);
    fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f);
    fwrite(&block_align, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);

    for (int i = 0; i < frames; ++i) {
        for (int c = 0; c < ch; ++c) {
            float v = (c == 0 ? l : r)[i];
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            const short s = (short)lrintf(v * 32767.0f);
            fwrite(&s, 2, 1, f);
        }
    }
    fclose(f);
    printf("  wrote %s (%d frames)\n", path, frames);
}

/* Two seconds of a strummed-ish chord in, then twenty seconds of hold. The
   assertions above can prove it is continuous and that it neither dies nor
   grows; only a listen can say whether it reads as a pad or as a loop. */
static void
render_demo(const LV2_Descriptor* d, const char* dir)
{
    Rig r = rig_new(d);
    level_p = 100.0f;

    const int blocks = 220;
    float* got = malloc((size_t)blocks * N * sizeof(float));

    static const double chord[] = { 146.83, 220.00, 293.66, 369.99, 440.00 };
    double ph[5] = { 0, 0, 0, 0, 0 };

    /* Strum at t=0, let it ring, press Capture at 1.5 s and release at 3 s -
       which is how the pedal is actually used. Capturing from the very attack
       records the voices still arriving one after another, and a loop of that
       replays them arriving, over and over. */
    for (int b = 0; b < blocks; ++b) {
        for (int i = 0; i < N; ++i) {
            const int t = b * N + i;
            float v = 0.0f;
            if (b < 60) {
                for (int k = 0; k < 5; ++k) {
                    const double onset = k * 0.12 * RATE;
                    if (t >= onset) {
                        const double env = exp(-(t - onset) / (6.0 * RATE));
                        v += (float)(0.18 * env * sin(ph[k]));
                    }
                    ph[k] += 2.0 * M_PI * chord[k] / RATE;
                }
            }
            r.in[i] = v;
        }
        if (b == 15 || b == 30) {
            capture_p = 1.0f; r.d->run(r.h, 0); capture_p = 0.0f;
        }
        memset(r.out, 0, N * sizeof(float));
        r.d->run(r.h, N);
        memcpy(got + (size_t)b * N, r.out, N * sizeof(float));
    }

    char path[512];
    snprintf(path, sizeof(path), "%s/sustain-demo.wav", dir);
    write_wav(path, got, NULL, blocks * N);

    free(got);
    rig_free(&r);
}

int
main(int argc, char** argv)
{
    if (argc != 2 && argc != 4) {
        fprintf(stderr, "usage: test-dsp <sustain.so> [--wav DIR]\n");
        return 2;
    }

    void* lib = dlopen(argv[1], RTLD_NOW);
    if (!lib) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }

    const LV2_Descriptor* (*get)(uint32_t) = dlsym(lib, "lv2_descriptor");
    if (!get) { fprintf(stderr, "no lv2_descriptor in %s\n", argv[1]); return 2; }

    uint32_t n = 0;
    while (get(n)) n++;

    printf("Driving %s:\n", argv[1]);
    check(n == 2, "binary exports exactly 2 plugins");

    const LV2_Descriptor* mono = find(get, MONO_URI);
    const LV2_Descriptor* stereo = find(get, STEREO_URI);
    check(mono != NULL, "mono descriptor present");
    check(stereo != NULL, "stereo descriptor present");
    if (!mono || !stereo) { printf("\nFAILURES\n"); return 1; }

    /* Mono only: Rig is a mono rig, and the state machine this exercises is
       one shared run() with no per-channel part to it. */
    test_high_at_startup_is_not_a_press(mono);
    test_dry_passes_through(mono);
    test_dry_plays_over_the_chord(mono);
    test_level_zero_is_dry_only(mono);
    test_hold_is_indefinite(mono);
    test_overdub_layers(mono);
    test_loop_is_audible_while_recording(mono);
    test_overlap_does_not_run_away(mono);
    test_nothing_cracks(mono);
    test_hold_has_no_seam(mono);
    test_length_sweep_is_smooth(mono);
    test_tank_delay(mono, stereo);
    test_smear_changes_the_held_audio(mono);
    test_fade_takes_only_the_chord(mono);
    test_fade_never_touches_the_dry(mono);
    test_fade_is_smooth_and_ends_clean(mono);
    test_extremes_are_stable(mono);
    test_stereo(stereo);

    if (argc == 4 && strcmp(argv[2], "--wav") == 0) {
        printf("\nRendering:\n");
        render_demo(mono, argv[3]);
    }

    printf("\n%s\n", failures ? "FAILURES" : "all checks passed");
    return failures ? 1 : 0;
}
