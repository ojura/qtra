# Native audio acts

`audio_pulse` draws three compositions from the captured system audio and the
64 frequency bands of its FFT. Changing the style keeps that analyzer, its
beat counters and the recent spectrum history running.

| Style | Composition |
| --- | --- |
| `city` | Layered orange and violet spectrum towers, luminous roof caps, windows, reflections and a receding street grid |
| `waterfall` | A rectangular stream of recent spectra, onset lines and a bright live frequency trace |
| `ring` | A spectrum ring around the cube, expanding shockwaves and a particle field |

The city and waterfall acts omit the circular geometry and hide the cube
by setting its scale to 0 after each animation step. The party's robots,
photographs, captions, now-playing card and Magic box are separate overlays,
and the choice of act does not change them. For these two acts the party
service sets the `effect` field of its scene to `0`, so the orbiting sphere,
the Möbius ribbon and the wireframe are off.

## Control

Build only the module:

```sh
cmake --build build/release --target agent_snippet_audio_pulse --parallel 3
```

Run it on the `render` executor with a request such as:

```json
{"style":"city","events":true,"stateFile":"/path/to/state.json","styleKey":"scene.audioStyle"}
```

When a request gives a state file, the module reads it every half second, and
`styleKey` is the dotted path of the field in it that selects `city`,
`waterfall` or `ring`. The caller supplies that path, because the file and its
format are the caller's; the DJ booth passes `scene.audioStyle`
(`booth/stage/modules.json`). When the field is missing, the selected style is
kept. When the file cannot be read or parsed, `styleKey` is empty or was not
given, or the field holds an unknown style, the current act is kept and the run
reports the problem in `styleFileError`. Pass `stateFile:""` to select the
style by request again. The module's handover passes both fields to its next
generation.

The default style is `ring`. A run whose request sets `style` to anything other
than `ring`, `city` or `waterfall` fails.

A coordinated drawing replacement (`snippet.replace`, [protocol.md](protocol.md),
"Module handover") makes the incoming module the installed generation and
selects its drawing routine. The audio runtime remains in the generation that
installed it, so the binding on the cube's step function keeps its ID and its
owner through later drawing replacements. `patch.entries` reports that owner
and the selected binding, and `module.list` reports, for the installed
generation, the `runtimePath` of the implementation whose runtime is kept.

A run with `restore:true`, or a release of the installed generation, removes
the visualizer and releases the binding through the host context of the bind.
If another module has bound the cube's step function since, that module's
binding stays selected.

Every run answers with `style`, `circularGeometry`, `cubeScale`, `vertices`,
`captureHops`, `historyRows`, `historyCapacity`, `waterfallRows`,
`sensitivity`, `dynamicRangeDb`, `events` and the capture device. The
waterfall draws the history of measured spectra: at most 96 of them, one
sampled about every 60 ms. The module samples the history under every style,
so a waterfall selected later starts with the spectra of the sound that was
already playing.

The waterfall's background and its cells, one per column of each history row,
are drawn by a single quad (`snippets/audio_waterfall.h`). Its fragment
shader reads the cells from a texture with one row per age, which holds what
each cell adds to a pixel: its colour times its faded alpha, and that alpha
squared. The texture is rewritten when a new row is sampled, about every
60 ms, from cell values cached per history row. The shader evaluates the
background and the cells at each of the framebuffer's sample positions, or
once at the pixel's centre where all samples fall in the same cell or gap, so
the quad's pixels match the multisampled rectangles the module drew before,
within the rounding described in `tests/test_audio_waterfall.py`. The onset lines, the grid and the live
spectrum above the stream stay triangles in `vertices`. `waterfallRows` is
the number of history rows drawn by the shader: `historyRows` while the
waterfall is drawn and its texture holds the history, and 0 otherwise.

## Verification

```sh
python3 -m unittest discover -s tests -p test_audio_acts.py -v
python3 -m unittest discover -s tests -p test_audio_waterfall.py -v
```

The test starts a private display and its own qtra host. It reads the live
default audio monitor and does not change the playback streams or the audio
routing. It checks that the city and waterfall acts render different images
that are not empty, that the capture hops keep counting across style changes,
that the history fills to its capacity of 96 rows and remains at that size, that
the state file selects the style, that an empty `styleKey` or an unknown style
in the file keeps the current style and reports `styleFileError`, that a
request with an unknown style is refused, that a release removes the
visualizer and unchecks its menu entry, and that the host does not log a
`QOpenGLShader::` message during the run. Set `AUDIO_ACT_CAPTURE_DIR` to a
directory to keep the test's two scene captures there for inspection.

`test_audio_waterfall.py` loads a probe module into its own host on a private
display. The probe draws a synthetic history both with the waterfall's shader,
through the module's drawing function, and as the rectangles the module drew
before, in multisampled framebuffers like the cube's, and the test checks that
the two images agree and that a waterfall drawn with the wrong drift is
reported.
