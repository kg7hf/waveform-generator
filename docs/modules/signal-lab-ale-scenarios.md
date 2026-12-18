<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- SPDX-FileCopyrightText: 2026 Paul R. Decker -->

# ALE scenario fixtures

## 1. Scope

A set of ready-made `signal-lab.scenario/1` files for receivers that listen for
2G ALE (MIL-STD-188-141). They impair a recording of any mono 48 kHz WAV: fading
channels, a stronger co-channel station, CW and RTTY neighbours, impulse noise, a
frequency offset, and three ways to make a receiver re-time in the middle of a
frame. Nothing here modulates ALE. The wanted signal is a WAV you supply, for
example one written by the [offline ALE example](../../examples/modem-core-ale/README.md).

The files are in [`fixtures/scenarios/ale`](../../fixtures/scenarios/ale) and are
checked by `tests/test_ale_scenarios.py` (CTest `wfg-ale-scenarios`). They need
the C++ renderer, `signal_lab_render`; the Python renderer rejects most of their
stages. Several stations in one WAV take a [chain](signal-lab-chain.md), which
calls the same renderer once per pass.

## 2. 50,000-foot view

```text
wanted.wav (ALE frames, mostly silence)
        |
        v
  signal_lab_render --scenario fixtures/scenarios/ale/<name>.json
        |   second_source -> watterson -> frequency_shift -> awgn -> sample_slip
        v
  impaired.wav (mono 48 kHz PCM24) + sidecar JSON
```

| File | Impairment | What it exercises in a receiver |
|---|---|---|
| `watterson-good.json` | two Rayleigh paths, 0.5 ms apart, 0.1 Hz spread, AWGN | slow fading with little multipath |
| `watterson-moderate.json` | 1 ms, 0.5 Hz | fading inside one frame |
| `watterson-poor.json` | 2 ms, 1 Hz | multipath over a good part of a symbol, fast fades |
| `weak-under-strong.json` | a second station 10 dB above the wanted one | capture and rejection of a co-channel station |
| `cw-carrier.json` | CW tone at 1500 Hz, 6 dB above the wanted level | a carrier inside the passband |
| `rtty-neighbour.json` | 50 baud, 170 Hz shift keying at 1900 Hz | a keyed neighbour |
| `impulse-noise.json` | two impulses a second, 20 ms decay | short bursts of energy |
| `offset-minus-16-hz.json` | whole-signal offset of -16 Hz | the frequency error case |
| `retime-challenger-delayed-path.json` | direct path plus a fading path 0.8 ms later | a competing alignment that comes and goes |
| `retime-challenger-clock-step.json` | 12 samples deleted at 1.05 s | a step in the sample clock |
| `retime-challenger-echo.json` | the wanted WAV added again, 24 samples late | a second copy at a fixed delay |

The Watterson rows use the delay and spread of the CCIR Good, Moderate and Poor
conditions (ITU-R F.520). The SNR in each file is the engine's label, measured in
its noise band against the reference level below. It is not a calibrated radio
meter reading, and the values (10 to 20 dB) are starting points for a sweep, not
thresholds for any receiver.

## 3. How to use it

Prerequisite: `signal_lab_render` built as described in the
[build guide](build-and-dependencies.md), and a mono 48 kHz PCM24 or PCM16 WAV.

```sh
signal_lab_render --source wanted.wav --scenario fixtures/scenarios/ale/watterson-poor.json \
  --output poor.wav --sidecar poor.json
```

Two scenarios read a second WAV named in the file, resolved relative to the
scenario: `weak-under-strong.json` reads `interferer.wav` and
`retime-challenger-echo.json` reads `wanted.wav`. Copy the scenario next to its
WAVs, or edit `source_path`.

Sweep the label by editing `snr_db` and the seed by editing `seed`. A seed
repeats the whole render byte for byte, and every stage keeps its own random
stream, so changing the noise level does not change the fading.

### Set the reference level yourself

Every fixture carries `reference_rms` and none uses `"reference": "auto"`. With
`auto` the renderer takes the RMS from the first to the last non-zero sample. An
ALE timeline is mostly silence between frames, so that average is far below the
RMS of a frame, the noise is scaled to it, and the delivered SNR is higher than
the label by the amount of silence. The fixtures hold `reference_rms` at `0.1`
as a placeholder. Replace it with the RMS of the unscaled wanted signal during a
frame; `source_gain_db` is applied on top of it.

`test_an_explicit_reference_delivers_the_labelled_snr_and_auto_does_not`
renders a 25 percent duty cycle tone both ways. With the frame RMS as the
reference, the noise lands within 1 dB of the label. With `auto` it lands several
dB lower, so the same scenario would have reported a better SNR than it
delivered.

### Check the keys you type

The C++ parser ignores an unknown top-level key (#62). A misspelled
`reference_rms` falls back to the default and every SNR in the sweep is off by a
fixed amount, with no message. Compare the sidecar's reported reference with the
value you meant before trusting a sweep.

## 4. Scientist and maintainer view

### Stage order and what each stage sees

The engine fixes the order: `second_source`, `watterson`, `frequency_shift`,
`awgn`, then the remaining stages, with `sample_slip` last because it changes the
stream length. A second station added by `second_source` therefore passes
through the same fading and offset as the wanted one. For a station with its own
channel, render it through its own scenario first and add the result; the
[chain driver](signal-lab-chain.md) does this.

### Levels of the second station

`second_source` measures the RMS of the selected excerpt including its silent
samples, and scales that to `reference_rms * 10^(source_gain_db/20) * 10^(-si_db/20)`.
An interferer WAV that is mostly gaps is therefore scaled up, and its frames land
louder than `si_db` says. Select only the active frames with `source_start_frame`
and `duration_frames`, or give the interferer a WAV with no long gaps.
`weak-under-strong.json` uses a negative `si_db`, which makes the second station
stronger than the wanted one.

### The three re-time challengers

A receiver re-times only when a different alignment scores better than the
current one, so noise alone cannot test it: noise raises the residual error but
never offers a competing alignment. The three fixtures manufacture one:

| Fixture | Competing alignment | Where it appears |
|---|---|---|
| `retime-challenger-delayed-path` | a Rayleigh path 0.8 ms (38 samples) behind a fixed direct path, 3 dB down | wherever the fade lifts the late path |
| `retime-challenger-clock-step` | every sample after 1.05 s arrives 12 samples (0.25 ms) early | once, at a known time |
| `retime-challenger-echo` | the wanted WAV again at +24 samples (0.5 ms), 3 dB down | for the whole overlay |

The clock step is the only fixture whose output is shorter than its input, by the
deleted samples. Position it inside a frame by choosing `at_seconds` from the
frame times of your WAV; 1.05 s is a placeholder.

### Determinism

Each file sets `seed`. The test renders every scenario twice and compares the
bytes. The Watterson and `second_source` stages add filter delay (215 frames for
the shared analytic filter), so outputs are not sample-aligned with the input
whenever either is on.

## 5. Plain-language intuition and a worked example

An ALE receiver listens for short bursts of tone shifts with long quiet gaps. To
see how it copes, play the same burst through different bad days on the band:
slowly fading, quickly fading, with a loud neighbour, with a carrier sitting
inside the passband, with static crashes, a few hertz off tune. Each fixture is
one such day, and the seed makes it repeatable so a change in the receiver is the
only thing that differs between two runs.

Worked example: how much does Poor fading cost at 10 dB?

1. Write `wanted.wav` with the offline ALE example, or use any WAV with bursts
   separated by silence.
2. Measure the RMS of one burst, for example 0.07. Set `reference_rms` to that in
   a copy of `watterson-poor.json`.
3. Render it for seeds 1 through 50 at `snr_db` 10. Decode each result with your
   receiver and count the frames accepted.
4. Render the same seeds with `watterson-good.json`. The difference in accepted
   frames is the cost of the extra multipath and faster fading in that receiver,
   at that label SNR, on that simulated channel.

## 6. Source reading order and tests

1. [`signal-lab-engine.md`](signal-lab-engine.md): the scenario grammar and the reference rules.
2. [`signal-lab-watterson.md`](signal-lab-watterson.md): path delay, spread and power.
3. [`second-source.md`](second-source.md) and [`frequency-shift.md`](frequency-shift.md): the overlay and the offset.
4. [`time-step-faults.md`](time-step-faults.md): `sample_slip`.
5. [`tests/test_ale_scenarios.py`](../../tests/test_ale_scenarios.py).

Invariants held by the test:

- the fixture directory holds exactly the documented set, and each file lists its stages in the documented order;
- every file has a positive `reference_rms`, no `reference` key, and `clip_policy` of `reject`;
- every scenario renders on a synthetic gated source and repeats byte for byte;
- only the clock step changes the output length, by exactly the deleted samples;
- an explicit reference delivers the labelled noise level within 1 dB, and `auto` does not.

What the tests do not show: that any receiver decodes any of these files, that the
labels match a radio's S-meter, or that a path delay in the fixtures corresponds
to a measured band condition. Those need a receiver run and, for the last, a
measurement.
