# Looperlative Sustain LV2 Plugins

![Sustain Stereo pedal](modgui/screenshot-sustain-stereo.png) ![Sustain pedal](modgui/screenshot-sustain.png)

Two LV2 audio plugins that capture a chord from their input and hold it
underneath whatever is played over the top, until it is faded away.

| Pedal | URI | I/O |
|---|---|---|
| Sustain | `http://looperlative.com/plugins/sustain` | 1 in, 1 out |
| Sustain Stereo | `http://looperlative.com/plugins/sustain_stereo` | 2 in, 2 out |

**They share one `sustain.so`.** `lv2_descriptor()` returns the mono pedal at
index 0 and the stereo one at index 1; every function is common to both and
`instantiate()` reads the channel count off the descriptor URI. `manifest.ttl`
declares both against the same binary, with a DSP TTL each and one shared
`modgui.ttl` — the same arrangement `artyfx.lv2` and the swh bundles already use
on this device.

The stereo pedal keeps a buffer per channel but **one** state machine, write
position, read position and loop length, so the two sides cannot drift apart and
the stereo image of the captured chord survives. Each side's diffusers and detune run at different
rates — 13.7/19.1/27.3/35.9 ms and 0.110/0.173 Hz on the left, 15.3/21.7/29.9/
39.1 ms and 0.127/0.191 Hz on the right — so a centred source does not collapse
the held chord to the middle.

## Features

- **Capture**: momentary. Press to start recording, press again to hold
- **No decay at all**: the held chord is a recording played back, so it sits at
  the captured level indefinitely rather than leaking away round a feedback loop
- **Audible overdub**: the loop runs and is heard from the first press, and
  what you play is summed into it each time round, so it builds under your hands
- **Accumulating smear**: the diffusion is inside the loop, so the held sound
  itself keeps changing instead of repeating
- **Fade**: momentary, one press. Ramps the held chord away and discards it;
  the live input plays straight through it
- **Configurable fade time**: 0.1 to 10 seconds for the chord to go
- **Length, Tone, Level and Smear**, from a plain loop to a sound that never repeats
- **Mono or stereo**, with the stereo version preserving the captured image
- **Real-time processing**: no allocation, locking or I/O in `run()`
- **MOD pedal UI**, so mod-ui draws a pedal rather than generic sliders

## How It Works

The pedal holds a **circulating loop**: a delay line whose output is fed back
into its own input, with the diffusers that Smear controls sitting inside that
feedback path. The signal goes round, is diffused a little further on every lap,
and the loop is what you hear.

1. **Idle**: audio passes through unchanged
2. **First Capture press**: an empty loop starts running, and you hear it. Play,
   and what you play is *summed* into it each time it comes round, so it builds
   up under your hands
3. **Second Capture press**: stops adding. The loop holds and goes on smearing
4. **Capture again**: starts a new empty loop
5. **Fade press**: ramps the held chord away over Fade Time and returns to idle.
   The live input is untouched throughout

**The loop is audible from the first press, and it accumulates.** That is the
whole of the overdub — you are playing onto something you can hear, and you stop
when it sounds right. While the window is open the feedback sits at 0.88 a lap,
so older layers recede about a dB each time round and a long overdub settles
instead of piling up. There is no minimum capture length: the loop is already
going round, so pressing the second time holds whatever is in it at that instant.

**Smear works on the held audio itself.** The diffusion is inside the loop, so it
accumulates: what you hear after ten laps has been through the diffusers ten
times, and the sound goes on changing for as long as it is held. Measured as how
much one lap still resembles the last: **0.87 at Smear 0** — a plain loop, which
is what Smear 0 should be — **0.3 by Smear 30**, and **around zero past 45**,
which is the loop ceasing to be identifiable as a loop at all.

The knob is curved rather than linear, because an allpass does almost nothing
until its coefficient is well up. Mapped straight through, everything audible
lived above about 50 on the dial and the bottom half did nothing.

**Smear lengthens the loop.** The diffusers are in the feedback path so their own
delay is part of the round trip, and it grows with the setting: at Length 0.8 the
loop actually comes round at about 0.71 s with Smear off and 1.03 s with it at
maximum. The delay line makes a fixed allowance for them so Length is close, but
it deliberately does not track the knob — see the Technical Details.

**Fade takes the chord and nothing else.** It is not a mute: the dry passes at
unity in every state the pedal has, so whatever you are playing stays audible
through a fade and afterwards. And it is one press, not two — when the ramp
reaches zero the loop is discarded and the pedal is back at idle, with nothing to
un-press and nothing left to come back round a Length later. Pressing Capture
during a fade cancels it and starts a new chord.

## Controls

Identical on both pedals, at port indices 0–6. The audio ports follow: 7 and 8
(`in`, `out`) on the mono pedal, 7–10 (`input_left`, `input_right`,
`output_left`, `output_right`) on the stereo one.

| Control | Range | Default | |
|---|---|---|---|
| Capture | momentary | — | open/close the injection window |
| Fade | momentary | — | ramp the held chord away and discard it |
| Fade Time | 0.1–10 s | 2.0 s | how long the chord takes to go |
| Length | 0.2–2 s | 0.8 s | how much is recorded. Short thickens to a drone, long keeps the phrase's identity |
| Tone | 0–100 % | 50 % | a lowpass on the output, 1.2 kHz to 12 kHz. How dark the held chord is |
| Level | 0–100 % | 80 % | the held chord against the dry, which always passes at unity |
| Smear | 0–100 % | 55 % | how hard the loop is diffused on every lap. A plain loop at 0, gone as a loop by about 45. It lengthens the loop as it rises |

Length is how much gets recorded, and it is read at the moment the capture
closes — turning it afterwards does not resize a loop that is already held. A
capture always runs at least this long plus the 50 ms crossfade, however early
the second press comes.

Capture and Fade are `pprops:trigger` ports: `run()` detects the rising edge, so
they must return to 0 between presses. mod-ui handles this itself — a click
sends 1 and the default comes back about 100 ms later. A host that latches them
at 1 will appear to work once and then jam.

**A port that is already high on the first block is not a press.** mod-host
hands both footswitches to the first `run()` after a restart sitting at 1.0, and
taken as an edge that dropped the pedal into its capture state before a note had
been played and left it there, recording over and over and never holding
anything. The edge detector takes its baseline from whatever the ports say on that
first block instead of assuming they arrive released, so a high one reads as
"already held". An edge needs a low block before it either way, so nothing is
lost; the only cost is that a press delivered in the plugin's very first block
is not seen.

## Building

### For the LoopPad device

```bash
./build-mod.sh                      # build + validate + write the tarball
./build-mod.sh --deploy root@HOST   # ...and install it on a running device
```

Cross-compiles against the LoopPad rootfs toolchain — the same compiler that
built the image, so the `.so` is ABI-identical to it by construction. Set
`LOOPPAD_ROOT` if `LoopPad_Unified` is not at `~/Sources/LoopPad_Unified`; the rootfs
must have been built at least once, since both the compiler and the LV2 headers
come out of `Buildroot/build/output`.

The build gates on three things that are all silent at build time and only show
up on the device: a host-architecture `.so` (the plugin never appears in the
browser), a missing modgui (generic sliders), and whether lilv can actually load
the bundle (bad Turtle, wrong port range, or a modgui path that does not
resolve).

The bundle goes to `/data/mod/lv2`, the only writable directory in `LV2_PATH`,
so it survives an A/B upgrade and needs no reflash. Afterwards restart both
services — **mod-host first**, because `S66modui` refuses to start while
mod-host is down:

```bash
ssh root@HOST '/etc/init.d/S65modhost restart && /etc/init.d/S66modui restart'
```

### Natively, for testing

```bash
make            # native bundle in sustain.lv2/
make test       # offline DSP checks against the native build
make verify     # load it with lilv and check it
make images     # regenerate the modgui screenshot and thumbnail
make install    # copy the bundle to ~/.lv2
```

`make test` builds `tools/test-dsp.c`, which dlopens the native `.so` and drives
the real LV2 entry points of both plugins. Every check in it stands for a
failure that is silent at build time — the loop playing back at double speed, a
hold that dies or runs away, a capture that truncates instead of layering, a
fade that takes the dry with it or leaves the loop behind, a click
on opening the injection window or dragging Length. Its header comment lists
them.

Since no assertion can say whether it *sounds* seamless, the harness will also
render a strummed chord and twenty seconds of hold to a WAV:

```bash
./build-test/test-dsp ./sustain.so --wav /tmp
```

`make verify` and `make images` need `python3`; `verify` also needs
`liblilv-0-0` and `images` needs Pillow.

## MOD pedal UI

`modgui.ttl` plus `modgui/` — an icon template, a stylesheet and the PNGs mod-ui
shows in the plugin browser. The pedal is drawn entirely in CSS apart from the
footswitch, which is mod-ui's own shared asset, so the bundle carries no
third-party artwork. `tools/make-modgui-images.py` renders the screenshots and
thumbnails from the same geometry the stylesheet uses; change one, change both.

`modgui.ttl` carries a `modgui:gui` block per pedal. Both point at the **same**
icon template and stylesheet: the template takes the name from `modgui:label`
and iterates the audio port lists generically, so it draws one or two jacks a
side with no edit, and `{{{cns}}}` namespaces the CSS per plugin so sharing one
file is safe. Only the screenshot and thumbnail differ, because the name is
painted into them.

## Technical Details

- Four states: idle, capturing, sustaining, fading out
- The loop is a circulating delay line with the diffusers **inside** its
  feedback path, so the smear accumulates. Hung on the output instead it is the
  same filter on the same loop every time round, which is a clean repeat with
  reverb on it - and measures as one: the lap correlation does not move however
  far the knob goes
- **The damping is not in the loop.** A one-pole lowpass applied on every lap is
  a loop gain under one at every frequency and everything leaks away; that, and
  not the feedback, is what made this architecture fade when it was first tried.
  Tone is on the output and stays there. Measured, the level holds to within
  0.8 dB over two and a half minutes at every Smear setting
- Feedback is 0.9995 while holding, applied once per lap rather than once per
  sample, so at a one-second loop it is about a quarter of a dB a minute
- The delay is a **whole number of samples**, and there is no detune. Both
  follow from the loop being read and rewritten every lap: a fractional read is
  an interpolation, and an interpolation applied on every lap is one filter
  applied a hundred times a minute. Measured, 10 kHz was 38 dB down after two
  minutes; Catmull-Rom at a zero fraction returns the sample itself exactly, and
  the same measurement comes back at 1.3 dB. The detune existed to stop a
  fixed-length loop combing into a static ring, and is not needed now the
  content is different on every lap
- The delay line makes a **fixed** allowance for the diffusers' group delay,
  taken at the middle of the Smear range, and deliberately does not track the
  knob. Tracking it is the obvious thing and it is unusable: the allowance
  swings fifteen thousand samples from one end of Smear to the other, so
  dragging the knob drags the delay line and the loop lurches - measured at 58x
  the material's own largest step, a crack rather than a glide
- Smear stops at an allpass coefficient of 0.62. Past that there is nothing to
  gain - 0.75 and 0.85 measured no less repetitive - and the diffusers' own
  delay grows fast enough to stretch a 0.8 s loop past 1.3 s
- A DC blocker sits in the loop: at a feedback this close to unity an offset
  would sit there for ever and eat headroom
- An alternating tiny offset keeps the states out of denormal range, since the
  loop never empties on its own
- The softclip is exactly transparent below its 0.7 knee and bounded at full
  scale, so the common case costs a compare rather than a floating-point divide
- Everything the inner loop touches is hoisted into locals and written back
  after. Left in the struct, the coefficients sit behind a pointer the compiler
  cannot prove the float stores miss, so every one is reloaded on every sample
- The fade ramp multiplies the **loop only**, never the sum, so the dry is
  bit-identical through a fade and out the other side
- Control ports come first in both plugins, so a `modgui:port` block's
  `lv2:index` — which is the index among the *control* ports — is the same
  number as the `lv2:index` in the DSP TTL
- The write position, the read position and the fade counter advance once per
  **frame**, not per channel; doing it per channel would play a stereo capture
  back at double speed
- A footswitch port that is already high on the first block is not a press.
  mod-host hands both switches to the first `run()` after a restart sitting at
  1.0, and read as an edge that strands the pedal mid-capture
- Measured on the device at 48 kHz in 64-frame blocks: 0.35 % of one core mono
  and 0.71 % stereo, against 0.53 % and 1.00 % for the looper it descends from
- Hard real-time capable

## Building without the LoopPad system tree

`build-mod.sh` makes the version that runs on the LoopPad. It needs the LoopPad
system's own build tree, which is not public. To build for an ordinary Linux
computer you only need a C/C++ compiler and the LV2 headers (`lv2-dev` on Debian
and Ubuntu):

```sh
make
```

### For 64-bit ARM Linux

Ubuntu's own ARM cross-compiler works (tested on Ubuntu 24.04):

```sh
sudo apt install make gcc-aarch64-linux-gnu lv2-dev
make clean
make CC=aarch64-linux-gnu-gcc
```

This replaces any PC build in `sustain.lv2/`. Copy that directory to `~/.lv2/`
on the ARM computer. Built on Ubuntu 24.04, the plugin needs glibc 2.27 or newer
there. It has not been tried on a LoopPad; `build-mod.sh` is still the way to
build for that.

## License

Copyright (C) 2026 Robert Amstadt

This program is free software: you can redistribute it and/or modify it under
the terms of version 3 of the GNU General Public License, as published by the
Free Software Foundation. It comes with NO WARRANTY. See [LICENSE](LICENSE).

On the device the pedal uses the footswitch picture that ships with
[MOD Audio's mod-ui](https://github.com/mod-audio/mod-ui). It is not part of
this repository.
