# Native audio acts

`audio_pulse` has three compositions driven by its existing system-audio
capture and 64-band FFT. Changing the style keeps that analyzer, its beat
counters and recent spectrum history running.

| Style | Composition |
| --- | --- |
| `city` | Layered orange and violet spectrum towers, luminous roof caps, windows, reflections and a receding street grid |
| `waterfall` | A rectangular stream of recent spectra, onset lines and a bright live frequency trace |
| `ring` | The original spectrum ring, cube, expanding shockwaves and particle field |

City and waterfall omit the circular geometry and hide the base cube after
each animation step. The party's robots, photographs, captions, now-playing card and Magic box
are independent overlays. For these acts the party service holds its separate
geometry effect at `0`, so the orbiting sphere and Möbius ribbon stay off.

## Control

Build only the module:

```sh
cmake --build build/release --target agent_snippet_audio_pulse --parallel 3
```

Run its snippet on the render executor with a request such as:

```json
{"style":"city","events":true,"stateFile":"/path/to/state.json","styleKey":"scene.audioStyle"}
```

The optional state file is read every half second, and `styleKey` is the
dotted path of its field that selects `city`, `waterfall` or `ring`. The caller
that owns the file says which field that is; the DJ booth passes
`scene.audioStyle` (`booth/stage/modules.json`). A missing field keeps the
selected style; a malformed file, a missing `styleKey` or an unknown style keeps
the current act and reports `styleFileError`. Pass `stateFile:""` to return to
direct style control. Both fields go to the next generation with the module's
handover.

The default style is `ring`. Native style requests reject unknown names.
A coordinated drawing replacement changes the installed module ID and selects
its drawing routine. The retained audio runtime keeps the same cube-step binding
ID and owner through subsequent drawing replacements. `patch.entries` reports
that owner and the selected binding; `module.list` reports the retained
implementation's `runtimePath` for the installed generation.

`restore:true`, or release of the installed generation, removes the visualizer
and releases its binding using the original owner's context. If another module
has since bound the cube step, its binding stays selected.

Status includes `style`, `circularGeometry`, `cubeScale`, `vertices`, `captureHops`,
`historyRows`, `historyCapacity`, `sensitivity`, `dynamicRangeDb`, `events` and
the capture device. The waterfall retains at most 96 real spectrum frames,
sampled about every 60 ms. It uses spectrum energy rather than a generated
waveform. History is collected during every style, so a later waterfall starts
with the sound that is already playing.

## Verification

```sh
python3 -m unittest discover -s tests -p test_audio_acts.py -v
```

The test opens a private display and a separate qtra process. It reads the live
default audio monitor without changing playback streams or audio routing. It
checks rendered city and waterfall images, capture-hop continuity across style
changes, bounded history, state-file control and fallback, invalid input and
clean release. Set `AUDIO_ACT_CAPTURE_DIR` to retain its two scene captures for
visual inspection.
