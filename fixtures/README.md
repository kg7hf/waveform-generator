# PCM24 fixture recipes

[tone-10s.json](tone-10s.json) describes a reproducible ten-second 1 kHz tone:
48 integer samples repeated 10,000 times, mono 48 kHz packed PCM24. Its peak code
is 1,048,576 (about -18.06 dBFS). The fixed period avoids platform sine/rounding
differences. The JSON is a reusable recipe, not an old test result.

```powershell
python host/generate_fixture.py fixtures/tone-10s.json build/fixtures/TONE.WAV
```

No encoder plugin is needed. Encoded fixtures belong with the module supplying
their producer. See [Encoder plugins](../docs/encoder-plugins.md) and
[How to use](../docs/how-to-use.md) for mixing interference and playing a file.
The recipe format is [fixture-recipe.schema.json](../schema/fixture-recipe.schema.json).

## Scenario fixtures

[scenarios/](scenarios/) holds example `signal-lab.scenario/1` files for
`signal_lab_render` (the C++ renderer). They use features the Python peer does not
have (`reference_rms`, Watterson, second source, wideband noise), so
they fail validation in `host/render_scenario.py`.

| File | Shows |
|---|---|
| `faded-cw.json`, `fsk-cw.json`, `markov-cw.json`, `pulsed-cw.json`, `swept-cw.json` | the CW interferer forms: Rayleigh-faded, FSK (RTTY), Markov on/off keyed, pulsed, swept |
| `second-source.json`, `second-source-fading.json`, `second-source-markov.json` | a second WAV as a co-channel interferer, plain, faded and on/off keyed; the interferer path is relative to the scenario file |
| `stable-streams.json` | `stream_id` on Watterson, AWGN and faded CW stages, so adding a stage leaves the others' random streams unchanged |
| `ale/*.json` | 2G ALE receiver conditions: CCIR Good/Moderate/Poor fading, a stronger co-channel station, CW and RTTY neighbours, impulse noise, a -16 Hz offset and three re-time challengers; see the [ALE scenario guide](../docs/modules/signal-lab-ale-scenarios.md) |
| `wideband/*.json` | MIL-STD-188-110D Appendix D wideband channel profiles at 6, 9 and 12 kHz noise bandwidth, read by `tests/test_wideband_profiles.py` and `tests/test_wideband_response.py` |

The grammar and every stage's fields are in the
[signal-lab engine](../docs/modules/signal-lab-engine.md) guide; there is no JSON
Schema for scenarios.
