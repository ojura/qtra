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

This command runs the real Croatian synthesis and mixes the line offline over a synthetic music bed:

```sh
python3 -B booth/render_voice.py --json
```

The default phrase is “Antonio, ovaj refren je za tebe. Pozdrav cijeloj ekipi.” To render other original text, pass it on stdin (at most 4096 characters):

```sh
printf '%s\n' 'Antonio, pozdrav cijeloj ekipi.' | python3 -B booth/render_voice.py --text-stdin --json
```

The command prepares the line with the service's `CroatianVoice` (`booth/service/speech.py`). It normalizes the phrase: it collapses the whitespace, and it cuts text longer than 170 characters at the last word boundary and ends it with a period. It synthesizes the line with the [neural voice](#the-neural-voice-in-the-service), or with Croatian espeak-ng when the neural voice fails; while the line is longer than 11.5 seconds, it drops whole words from the end and synthesizes the line again. Finally it converts the result with the service's ffmpeg filters. The report contains the supplied text (`sourceText`), the text that was synthesized last (`spokenText`), whether the line was shortened (`shortened`) and the voice that spoke it (`spokenBy`).

The audit hook in the parent process lets only three resolved executables start: the Python interpreter (for edge_tts), espeak-ng and ffmpeg, each with its reviewed argument list, its private voice files, the fixed working directory and a minimal environment. Each permission allows one process start, from the thread that registered it. edge_tts and espeak-ng read the text on stdin. edge_tts writes an MP3 and reaches Microsoft's service over the network, and it is the only process that gets the voice dependency folder on its import path (`PYTHONPATH`). ffmpeg gets an empty stdin, may open only local files (`-protocol_whitelist file`) and writes mono PCM16 WAV. The hook rejects every other process start, every network connection from the renderer's own process, every opening of a media device and every write outside the private directory (and, during an export, the export directory). `booth/rehearsal.py` keeps rejecting every process start.

The waveform measurements are the duration, the sample format, the RMS and peak levels in dBFS, the count of nonzero samples, the count of samples at the PCM16 endpoints (-32768 and 32767) and, for the mix, the count of samples that had to be limited. The synthetic bed consists of tones at 220, 330 and 440 Hz. A raised-cosine gain curve lowers the bed by 10 dB over 0.48 seconds before the voice and raises it back over 0.88 seconds after the voice. The report gives the bed's gain before the duck, during the voice and after the restore, each measured as the power of the ducked bed relative to the unducked bed over the same frames; the gain at the end; the largest gain change between two consecutive samples; and the RMS level of the voice relative to the ducked bed. The command does not open Spotify or an audio player.

The command removes both WAV files after measuring them. With `--export`, it first copies `voice.wav` and `mix.wav` into a new directory:

```sh
python3 -B booth/render_voice.py --export /tmp/virtual-dj-voice-preview --json
```

The parent of the export directory must exist, and the export directory itself must not. When the export fails, the command removes the partial copies and the new directory. The JSON result lists the exported paths in `exportedFiles` only when the export succeeds; a run without `--export` reports the measurements and `privateOutputs: cleaned`. Each error includes the stage that failed (`stage`) and, when they are known, the exit status (`returnCode`) and the stderr of the process. An unexpected operation denied by the guard fails the run even when lower-level code catches the exception. Run this command as a Python process of its own, because its audit hook stays installed until the process exits.

The file measurement reports `pronunciationVerification` and `audibleVerification` as `unperformed`. Add observations from listening only after a playback check explicitly authorized by the user.

### Measured default phrase

On 2026-11-17, the default phrase was rendered without shortening, with the local espeak-ng binary and `/usr/bin/ffmpeg`. `booth/render_voice.py` and `booth/rehearsal.py` both exited with status 0. The file command passed all 18 guard checks, reported an empty `sideEffectAttempts` list and removed its private WAV files. `booth/rehearsal.py`, running all four suites, passed 80 tests: 19 karaoke, 31 speech, 16 renderer and 14 CLI tests.

| Measurement | Prepared voice | Voice with synthetic bed |
| --- | ---: | ---: |
| Duration | 3.752333 s | 6.612333 s |
| Samples | 180112 | 317392 |
| Sample format | 48 kHz, mono, PCM16 | 48 kHz, mono, PCM16 |
| RMS | -20.3672 dBFS | -21.4239 dBFS |
| Peak | -3.0000 dBFS | -2.4649 dBFS |
| Samples at the PCM16 endpoints | 0 | 0 |
| Nonzero samples | 138507 | 317282 |

The bed's measured gain was -9.99984 dB during the speech, and 0 dB before the duck and after the restore. After the 0.48-second duck and the 0.88-second restore, the gain ended at 1.0, and the largest change of the envelope between two consecutive samples was 0.00004662. The RMS level of the voice was 12.3782 dB above that of the ducked bed. Every sample of the mix stayed within the PCM16 range, so `limitedSamples` was 0. These measurements establish the levels and the timing in the files. Pronunciation and intelligibility on the speaker are listening observations, and they have not been made.

## Observed morning dedication: request 302

On 2026-11-17, the audience asked again for the spoken dedication to Zdenko after it had been missed. The exact line
“Zdenko, ova je za tebe!” was rendered with `hr-HR-GabrijelaNeural` and played once,
for **2.904 seconds**, over **q162, The Selecter, On My Radio**. q161 was considered first,
but it ended on its own before the mixer was invoked.
A fresh preflight check bound the single playback to q162 and to the actual `juraj-legion`
device. The speech process (paplay) exited with code 0. Spotify stream 2279 stayed on the
same Bluetooth sink 2329, and both of its channel levels went **65536 → 44649 → 65536**
through the mixer's 10 dB duck and restore. The service's automatic speech stayed
disabled; the line was played through `SpotifyMixer` directly.

The MP3 and the WAV were removed once the outcome was recorded. The edge_tts environment
that rendered the line, a Python virtual environment in /tmp, stayed available for the rest
of that session. The espeak-ng file measurements above are a separate result, and the
performances cancelled overnight stay cancelled.

## The neural voice in the service

The service prepares every spoken line with `hr-HR-GabrijelaNeural`, the voice of the
morning dedication. `CroatianVoice` (`booth/service/speech.py`) runs `python3 -s -m edge_tts --voice
hr-HR-GabrijelaNeural --file - --write-media neural.mp3` with the service's own interpreter
(`sys.executable`). The voice dependency folder (`voice_folder` in `booth/service/deps.py`)
is the only entry of the process's `PYTHONPATH`, and `-s` leaves out the user's site directory. The
text goes to edge_tts on stdin, and ffmpeg decodes the MP3 to a mono WAV. While the line is
longer than 11.5 seconds, `CroatianVoice` drops whole words from the end and renders the
line again. Then it applies the same ffmpeg filters and the same 12-second limit as for
espeak-ng. When edge_tts is not installed in the voice dependency folder, or any step of
the neural preparation fails (for example, edge_tts exits with an error or does not answer
within 15 seconds), espeak-ng speaks the line instead.

A prepared line (`PreparedSpeech`) records in `voice` the voice that spoke it and, after a
fallback, records in `fallback` why the neural voice did not speak it. Each ready
preparation in the service's state and each entry of `speech-history.json` for a prepared
line report the same two facts as `voice` and `voiceFallback`. The speech state also gives
the voice that speaks first (`voice`) and the one that speaks when it fails
(`fallbackVoice`). The scheduler, the admission checks and the mixer described below work
the same way for both voices.

`booth/render_voice.py` rehearses the same path. Its renderer allows the edge_tts command,
the MP3 decoding and the conversion only when they have exactly the form used by the
service, and only the edge_tts process gets the voice dependency folder. edge_tts is the
only one of these processes that uses the network, and the renderer restricts ffmpeg to
local files. The report gives the voice that spoke in `spokenBy`. On 21 November, at a load
average of 37, a 5.0-second line took 1.6 to 1.8 seconds in edge_tts and 1.95 to 2.4 seconds
for the whole preparation once warm; the first render, from a cold start, took 4.1 seconds
in edge_tts and 4.8 seconds for the whole preparation.

## Prepare a dedication

1. Leave playback as the host decided it. An explicit pause stays in force for the whole silent rehearsal.
2. Choose the requested occurrence and the exact wording, including the name. Leave the dedication text of ordinary tracks empty.
3. Prepare the line while its request is still upcoming. Inspect the request's preparation entry: `requestId`, `occurrenceUid`, `text`, `status` and `ready`; for a ready line also `seconds`, `voice` and, after a fallback, `voiceFallback`; for a failed preparation, `error`. Fix the cause of a failed preparation before the occurrence begins.
4. At admission, require a fresh observation of playback and an occurrence UID that is a nonempty string. Use the source's own `observedAt`, its progress, its pause and buffering flags and the identity of the output device. Derive the start of the occurrence from the observed progress, so that a clip that became ready after the song started still counts as late when the first observation of the song arrives late.
5. An automatic clip that misses the opening of its song stays `missed`. A manual dedication needs a new, deliberate request and the current verified occurrence. It may be prepared on demand, and before playback the service checks the occurrence, the device and the cancellation generation again.
6. Read the result in the lifecycle history. `queued` means the work was accepted, `starting` means a prepared job is being handed to the mixer, and `speaking` means the mixer called its startup callback. A `completed` entry includes the evidence of a successful process exit, with `audibleVerification: unperformed`. `failed`, `cancelled` and `missed` entries give their actual outcome, with the reason in `error`.
7. Keep cancellations in force and requests idempotent across retries. Reuse the request ID when recovering the same request, and use a new ID only for an announcement that is newly intended. Do not undo a pause, a skip or a device change to save old speech.

On a new install, the service's `speechEnabled` setting defaults to false, so speech stays disabled until it is configured for an intended session. The controller can read the preparations and the attention entries in the speech state, and speech being available does not give permission to play.

## Prepare karaoke

1. Before inviting a performer, select the exact recording and usable timed lyrics. Check the order of participants, the duration, the bounds of the cues and, where relevant, the pronunciation or the split into syllables.
2. Preload the sheet for the recording URI. The first accepted observation that matches binds the sheet to that occurrence's UID; save that binding. When the catalogue relinks the track, the UID can stay the same; a repeat of the same URI is a different occurrence and needs a deliberate new turn.
3. Use one source clock. For Spotify, `clockValidUntil` is the observation's own `observedAt + 10000`, in milliseconds since the epoch. A timestamp taken while rendering must never renew that deadline. A sheet with a manual clock keeps its own start, pause, resume and seek commands.
4. Check the cases of a start, an exact zero position, a pause, buffering, a seek backward and forward, expiry, a reconnection and a repeated recording. A held or stale clock keeps its position steady. The native renderer advances the position only for a playing snapshot, and only up to the supplied deadline.
5. Before the performance is ready, inspect the stage rendered on a private display at the intended viewing size. Confirm the words, the active cue, the title and the order of performers. Report this visual check separately from the result of the Python suites.

The [karaoke format](README.md#karaoke) defines the cue input, and the [playbook](PLAYBOOK.md#karaoke) gives the procedure for the performance.

## Server and renderer integration

For each accepted observation, the server calls `Karaoke.observe(current, connected, stamp)` before it renders snapshots or passes the observation to `DedicationAudio`. When `observe` returns true, the server saves `Karaoke.saved()` in its settings. Making a snapshot only reads the sheet, and the snapshot is a deep copy of the public cue data.

In a Spotify snapshot, `clockState` is `running`, `paused`, `buffering`, `invalid`, `stale`, `unmatched` or `disconnected`. An invalid clock has `clockValidUntil: 0`, a stale clock keeps its original deadline, and both report `status: held`. An unmatched or disconnected sheet reports `status: waiting`. For a playing snapshot, the native renderer adds `max(0, min(now, clockValidUntil) - sampledAt)` to the position and then places the cues as usual.

The bridge reports the booleans `nowPlaying.clockValid` and `playbackState.clockValid`. When `nowPlaying.clockValid` is present and is anything other than `true`, karaoke and speech hold, even when `progressMs` contains a number. Karaoke keeps the last position accepted from a valid measurement, and an invalid fallback value does not replace it. Speech and the native renderer also hold when `playbackState.clockValid` is present and not `true`, even when `nowPlaying` reports a valid clock. When the flag is absent, as with older clients, karaoke and speech accept the clock and still check the position and the observation time. The flag does not renew the karaoke deadline.

The server passes each accepted observation and the playback state to `DedicationAudio.observe(current, requests, playback_state=...)`. The playback state supplies the identity of the output device and the explicit pause and buffering flags. Keep the source's timestamp: replacing it with the time when a controller rendered or polled the observation would make a stale observation look fresh.

`SpotifyMixer.play(prepared, valid, stop, on_started=...)` calls the startup callback only after the player process has been created and the job has passed its checks again. A successful return is evidence that the process exited with status 0. Keep that evidence when publishing completion, and leave the audience verification to an actual, observed performance.

## Exceptional provider handoff

Spotify is the normal music source. When a preparation fails, inspect the failure; the service does not open YouTube or another player because of it. Use an external source only when the need for it has been explicitly coordinated and the material, the order of participants, the visible window, the timing and the return to Spotify are prepared.

The [playbook's procedure for a rare external source](PLAYBOOK.md#a-rare-external-source) has one agent perform the whole handoff and requires an observed player state at each transition. Rehearse those decisions with fixtures. `booth/rehearsal.py` does not open a provider, contact the party service's Spotify controller, pause or resume Spotify, or change the audio routing: its guard rejects every process start and every network connection. While rehearsing, leave playback as the host decided it.
