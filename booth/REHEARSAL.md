# Silent karaoke and speech rehearsal

Run the repeatable logic checks from the repository root:

```sh
python3 -B booth/rehearsal.py
python3 -B booth/rehearsal.py --suite karaoke --json
python3 -B booth/rehearsal.py --suite speech --verbose
python3 -B booth/rehearsal.py --suite voice-render --json
```

Without `--suite`, the command runs all four suites: karaoke, speech, voice-render and render-cli. `--json` prints the result as one JSON object, and `--verbose` adds the output of each test. `--timeout SECONDS` limits the total time of the selected suites; it defaults to 60 seconds and accepts values above zero up to 600. The command exits with status 0 when every selected suite ran and passed, every guard check passed and the cleanup completed. A skipped test, an empty suite, an unexpected attempt at a side effect or a worker thread still running at the end fails the run. When the rehearsal fails, the command exits with status 1, and invalid arguments make argparse exit with status 2.

The audit hook stays installed through the cleanup until the process exits, so run the command as a Python process of its own, and have any caller start it as a child process: imported and run inside the party server or another long-running process, it would leave its hook installed there.

## Cases covered by the suites

The runner installs the guard first and then imports its four suites. The karaoke cues and dedication phrases in the fixtures are original text. The speech suite uses fake prepared clips, fake playback processes and fake Pulse streams. The renderer suite (voice-render) uses fake executors and private PCM fixtures, and the CLI suite (render-cli) runs `render_voice.py` with a fixture renderer and tests the cleanup, the explicit export, the reporting of failures and the narrow permissions granted by the guard for the renderer's processes and for the export. The temporary history, database and WAV files are all created in one private temporary directory, and the runner removes it after the run. The tests do not use the party server, Spotify, provider logins, microphones or audio devices.

| Area | Cases and required result |
| --- | --- |
| Recording and occurrence | A cue sheet binds to the UID of the first accepted observation that matches it, keeps that binding when the catalogue relinks the track and when the sheet is saved and loaded again, and waits when the same URI appears with a different UID. Reading a snapshot does not change the binding. |
| Clock and zero position | An explicit numeric zero is a valid position. A missing, boolean, nonfinite, negative or future clock value holds the lyrics and does not admit speech. An explicit invalid `clockValid` also holds them, even when a field kept for compatibility contains a numeric zero. A seek backward or forward takes the new measured position as its anchor. |
| Pause, buffering and expiry | An explicit pause or buffering flag holds the clock even when `playing` is true. Interpolation of a Spotify position stops at the fixed deadline ten seconds after the source observation. Repeated snapshots do not extend that deadline. |
| Preparation before the turn | An automatic dedication plays only a clip that was ready before its exact occurrence started. A missing or late preparation makes the dedication `missed`, and a synthesis that finishes later does not revive that occurrence. |
| Cancellation | A pause, an interruption, a change of occurrence or output device, and disabling speech cancel the queued or active job. Returning to the earlier track or device, or resuming, does not bring the job back. A preparation that finishes after its request was removed or speech was disabled is closed. |
| Speech lifecycle | Queueing, player startup, completion, failure, cancellation and a missed opening are recorded as separate statuses. A job fails when the evidence of completion is missing or the process exits with a nonzero status. |
| Mixer and volume | The mixer's fades, run on fake Pulse streams, change only the selected Spotify stream, restore both of its channel levels, stop when the output changes, and keep a newer volume set by the host. |
| Recovery and bounds | A dedication plays once across repeated observations and a restart. A manual request retried with the same stable ID is idempotent. The preparation state covers at most the next three requests and the current one. |
| Exceptional attention | When local speech is unavailable, or the preparation for an upcoming request fails, the speech state adds an entry to `attention`. A failed manual preparation is recorded in the lifecycle history. Ordinary requests and those attention entries do not start another provider. |

Before the suites, the runner checks its own guard. The probes for starting a process and for HTTP go through Python's real code paths, and the functions behind the audit hook that would start the process or send the request are replaced by sentinels that raise an error, so a broken hook still does not let a probe run a process or reach the network. The other entry points are checked with synthetic audit events. Together the checks cover process execution, HTTP, sockets and DNS, changes of the working directory, writes outside the private directory, writable opens of relative paths, and changes through the descriptor of stdout. Writing, renaming and deleting a private file and using a private SQLite database must still work.

An unexpected operation denied by the guard fails the whole run, even when the application code catches the exception. The guard applies to every thread of the process, the test workers as well as the main thread: it blocks subprocesses, network and local-service sockets, opening media devices, filesystem links and writes outside the private directory. It rejects writable opens of relative paths because Python's `open` audit event omits the `dir_fd` argument of `os.open`, and without it the directory of a relative path is unknown to the guard.

## Reading the result

The JSON report contains `status`, `suites` (each suite's test count, failures and skipped tests), `guardChecks`, `sideEffectAttempts`, `threadsRemaining`, `errors`, `privateOutputs` and the elapsed time (`elapsedSeconds`). `audibleVerification` is always `unperformed` for this silent command. A failed report includes the captured test log (`testLog`); a passing JSON report includes it only with `--verbose`.

After a timeout, the runner does not start the next selected suite. It prints its report to the original output streams, saved when it started, because a test that is still running can change `sys.stdout`. It keeps the guard installed, and when a worker thread is still running, it exits at once with a nonzero status. When the cleanup runs while a worker thread is still alive, the runner sets `privateOutputs` to `cleanup_unresolved` and reports the private directory in `privateDirectory`; inspect that directory after the process has exited. A normal passing run reports `cleaned`, and a cleanup that raises an error reports `cleanup_failed`.

The suites test scheduling, occurrence identity, clock behavior, mixer commands, the validation of the file renderer's commands, and failure handling. Native stage rendering has its own [renderer checks](docs/stage.md). The file command below measures waveforms that were actually synthesized. Pronunciation and intelligibility on the intended speaker are separate observations.

## File-only speech measurements

Run actual Croatian synthesis and an offline synthetic-bed mix:

```sh
python3 -B booth/render_voice.py --json
```

The original default phrase is “Antonio, ovaj refren je za tebe. Pozdrav cijeloj ekipi.” To supply different original text, pass it through stdin:

```sh
printf '%s\n' 'Antonio, pozdrav cijeloj ekipi.' | python3 -B booth/render_voice.py --text-stdin --json
```

The command uses the service's `CroatianVoice` preparation algorithm. It normalizes the phrase, shortens whole words when required by the duration limit, synthesizes with the neural voice described below, or with Croatian espeak-ng when that fails, and converts the result with the existing ffmpeg filters. The report retains the supplied text, the actual last synthesized text and the voice that spoke it.

The parent audit hook permits only the resolved Python (for edge_tts), espeak-ng and ffmpeg executables with the reviewed argument lists, private voice files, fixed working directory and minimal environment. Each permission belongs to one launching thread and one process. edge_tts and espeak-ng receive text on stdin; edge_tts writes an MP3 and is the only process given the voice dependency folder, and it reaches Microsoft's service over the network; ffmpeg receives closed stdin, uses the file protocol and emits mono PCM16 WAV. Every other process, network connection from the renderer itself, media-device open and nonprivate write is rejected. The logic command above keeps its blanket process denial.

Waveform measurements include duration, sample format, RMS and peak dBFS, nonzero samples, PCM endpoint counts and mixed-sample limiting. The original synthetic bed contains 220, 330 and 440 Hz tones. Raised-cosine gain changes duck it by 10 dB over 0.48 seconds and restore it over 0.88 seconds. The report measures gain over matching source-frame windows, the final restored gain, the largest envelope step and the voice-to-ducked-bed RMS ratio. It does not open Spotify or an audio player.

Both WAVs are removed after measurement. An explicit export writes `voice.wav` and `mix.wav` into a new directory:

```sh
python3 -B booth/render_voice.py --export /tmp/virtual-dj-voice-preview --json
```

The export parent must exist, and the requested directory must not exist. An export failure removes the owned partial files. The JSON result contains the exported paths only when export succeeds; ordinary runs return measurements and `privateOutputs: cleaned`. Errors include the failing stage and process status when available. Unexpected denied operations fail the result even when lower-level code catches their exception. Run this command as its own Python process because its audit hook remains installed through exit.

File measurement leaves `pronunciationVerification` and `audibleVerification` as `unperformed`. Listening observations can be added only after an explicitly authorized playback check.

### Measured default phrase

The default phrase rendered without shortening on 2026-11-17, using the local espeak-ng binary and `/usr/bin/ffmpeg`. Both commands exited successfully. The file command passed all 18 guard checks, recorded zero unexpected side-effect attempts, and removed its private WAVs. The combined logic command passed 80 tests: 19 karaoke, 31 speech, 16 renderer and 14 CLI tests.

| Measurement | Prepared voice | Voice with synthetic bed |
| --- | ---: | ---: |
| Duration | 3.752333 s | 6.612333 s |
| Samples | 180112 | 317392 |
| Sample format | 48 kHz, mono, PCM16 | 48 kHz, mono, PCM16 |
| RMS | -20.3672 dBFS | -21.4239 dBFS |
| Peak | -3.0000 dBFS | -2.4649 dBFS |
| PCM endpoint samples | 0 | 0 |
| Nonzero samples | 138507 | 317282 |

The measured bed gain was -9.99984 dB during speech and 0 dB before ducking and after restoration. The 0.48-second duck and 0.88-second restore ended at gain 1.0, with a maximum per-sample envelope step of 0.00004662. The voice-to-ducked-bed RMS ratio was 12.3782 dB. The mix required zero sample limiting. These measurements establish the file levels and timing; pronunciation and speaker intelligibility remain unperformed listening observations.

## Observed morning dedication: request 302

On 2026-11-17, the audience renewed the missed Zdenko dedication. The exact line
“Zdenko, ova je za tebe!” was rendered with `hr-HR-GabrijelaNeural` and played once,
for **2.904 seconds**, over **q162, The Selecter, On My Radio**. q161 was initially
considered, but its natural transition happened before any mixer invocation.
Fresh preflight bound the only playback to q162 and the actual `juraj-legion`
device. The speech process exited with code 0. Spotify stream 2279 stayed on the
same Bluetooth sink 2329; both channel levels followed **65536 → 44649 → 65536**
through the existing 10 dB duck and restoration. Global speech remained disabled.

The completed MP3/WAV were removed after the outcome was recorded; the natural-voice environment remains
available for the current live session. The earlier silent espeak-ng measurements
retain their separate results, and the overnight cancelled performances remain
cancelled.

### The neural voice in the service

The service's speech now prepares every line with this voice. `CroatianVoice`
(`booth/service/speech.py`) runs `python3 -s -m edge_tts --voice
hr-HR-GabrijelaNeural --file - --write-media neural.mp3` from the booth's
voice dependency folder (`booth/service/deps.py`), alone on its import path,
with the text on stdin, decodes the
MP3 to a mono WAV with ffmpeg, shortens whole words while the line is longer than
11.5 seconds and renders it again, and then applies the same ffmpeg filters and
12-second limit as before. When edge_tts is missing or exits with an error or
does not answer within 15 seconds, espeak-ng speaks the line instead. Each
prepared line, each preparation in the service's state and each entry of
`speech-history.json` names the voice that spoke it (`voice`) and, after a
fallback, why the neural voice did not (`voiceFallback`). The scheduler,
admission checks and mixer below are unchanged.

`booth/render_voice.py` rehearses the same path: its renderer admits the
edge_tts command, the MP3 decoding and the conversion in exactly these forms, and
only the edge_tts process gets the voice dependency folder and network access. Its
report says which voice spoke in `spokenBy`. On 21 November, at load average 37,
a 5.0-second line took 1.6 to 1.8 seconds in edge_tts once warm and 1.95 to 2.4
seconds for the whole preparation; the first, cold render took 4.1 and 4.8
seconds.

## Prepare a dedication

1. Keep the host's current playback decision. An explicit pause remains in force throughout silent rehearsal.
2. Choose the requested occurrence and exact wording, including the name. Keep ordinary tracks' dedication text empty.
3. Prepare while that request is still upcoming. Inspect its preparation entry: `requestId`, `occurrenceUid`, `text`, `status`, `ready`, and, when available, `seconds` or `error`. A failed preparation needs a concrete correction before the occurrence begins.
4. At admission, require a fresh playing observation and a nonempty string occurrence UID. Use the actual source `observedAt`, progress, pause/buffering flags and output-device identity. Derive the occurrence start from the observed progress; receiving the first observation late must not make a late clip appear early.
5. An automatic clip that misses that opening stays `missed`. A separate manual dedication needs a new, deliberate request and the current verified occurrence. It may prepare on demand, then must revalidate the occurrence, device and cancellation generation before playback.
6. Read the lifecycle result. `queued` means accepted work, `starting` means a prepared job reached the mixer, and `speaking` means the mixer reached its startup callback. `completed` carries successful process-exit evidence with `audibleVerification: unperformed`. `failed`, `cancelled` and `missed` retain their actual outcomes.
7. Preserve cancellation and idempotency across retries. Reuse the request ID when recovering the same request; use a new ID only for a newly intended announcement. A pause, skip or device change must not be undone to salvage old speech.

The new-install server policy keeps speech disabled until configured for an intended session. The controller can inspect preparation and exceptional attention without treating availability as permission to play.

## Prepare karaoke

1. Select the exact recording and usable timed lyric material before inviting a performer. Check the participant order, duration, cue bounds and pronunciation or syllable splits where relevant.
2. Preload against the recording URI, then bind to the first accepted matching occurrence UID. Persist that binding. Catalogue relinking may preserve the UID; a repeat of the same URI has a different occurrence and needs a deliberate new turn.
3. Use one source clock. For Spotify, `clockValidUntil` is the actual `observedAt + 10000` in epoch milliseconds. A rendering timestamp must never renew that deadline. Explicit manual-clock sheets retain their separate start/pause/seek semantics.
4. Check the start, exact zero, pause, buffering, backward seek, forward seek, expiry, reconnect and repeated-recording cases. A held or stale clock keeps a stable position. The native renderer interpolates only a playing snapshot and caps elapsed time at the supplied deadline.
5. Inspect the privately rendered stage at the intended viewing size before the performance is ready. Confirm the words, active cue, title and performer order. Keep this visual observation separate from the Python suite result.

The maintained [karaoke format](README.md#karaoke) defines cue input, and the [playbook](PLAYBOOK.md#karaoke) covers the performance procedure.

## Server and renderer integration

The accepted-observation path calls `Karaoke.observe(current, connected, stamp)` before rendering snapshots or notifying audio. Save `Karaoke.saved()` when `observe` returns true. Snapshot generation is a pure read and deep-copies the public cue data.

Spotify snapshots expose `clockState` as `running`, `paused`, `buffering`, `invalid`, `stale`, `unmatched` or `disconnected`. Invalid clocks have `clockValidUntil: 0`; stale clocks retain their original deadline and report `status: held`. An unmatched or disconnected sheet waits. For a playing snapshot, native interpolation adds `max(0, min(now, clockValidUntil) - sampledAt)` before applying its usual cue position handling.

The bridge exposes boolean `nowPlaying.clockValid` and `playbackState.clockValid`. A present value other than boolean true holds the consumer, regardless of numeric compatibility fields. Karaoke keeps its last accepted measured position and does not replace that cache with an invalid fallback. Speech also respects invalid metadata from the raw playback state. An absent flag preserves older-client compatibility while the consumers still validate position and observation time. The bridge flag does not renew the karaoke deadline.

Pass accepted source observations and the playback state to `DedicationAudio.observe(current, requests, playback_state=...)`. The playback state supplies the output-device identity and explicit pause/buffering flags. Do not replace the source timestamp with the time a controller happened to render or poll it.

`SpotifyMixer.play(prepared, valid, stop, on_started=...)` calls the startup callback only after player creation succeeds and the job is revalidated. Its successful return is process evidence. Keep that evidence when publishing completion; leave audience verification to an actual observed performance.

## Exceptional provider handoff

Spotify is the normal music source. A preparation failure is a reason to inspect the failure; it does not automatically open YouTube or another player. Use an external source only for an explicitly coordinated need with prepared material, participant order, visibility, timing and a return plan.

The [playbook's source-handoff procedure](PLAYBOOK.md#a-rare-external-source) assigns one owner and requires observed player state at each transition. Rehearse those decisions with fixtures. This command never opens a provider, contacts the production controller, pauses or resumes Spotify, or changes audio routing. Preserve the host's current playback decision while rehearsing.
