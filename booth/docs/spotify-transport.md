# Spotify transport and playback observations

The request service controls Spotify through the desktop client's own debugging
connection when that connection is open, and otherwise through the signed-in
Spotify web player in a browser (the web controller). Through either
connection, queue and transport commands reach the active Spotify Connect
device: the desktop client's player core sends them to that device, whether it
is this computer or another one, and the web player sends them through its
Connect controller (Harmony). `spotify.control` in the published state says
which connection serves the observations and the writes, and why ([Which
connection observes and writes](#which-connection-observes-and-writes)).
Search opens Spotify's own search route in the client and reads the result
rows. The reorder
operations below change only the order of occurrences that are already in the
queue, and an addition is confirmed when a newly observed occurrence appears.

Every client operation uses a connection that already exists: the desktop
client's debugging connection, or a Spotify page already listed by the browser
controller. When neither exists, the operation fails with an error that asks
for the connection to be prepared, and it does not open a tab or prepare a
target. A page that the browser controller lists later is attached by the next
operation. Only `python3 booth/service/spotify_reconnect.py ensure` opens a
controller tab, and only when someone runs it.

## Spotify and other players

Spotify is the primary player for the party. Do not open, start or leave a
YouTube or other provider's video playing in the background. An external
karaoke cue needs explicit coordination with the live DJ, one person in charge
of that player, and a verified pause of Spotify before the provider's audio
starts. The provider must be stopped and verified silent before Spotify
resumes. Preparation or a search result alone is not a playback cue. Leave the
microphone, output device, routing and volume settings as they are.

## Pause and resume through Spotify Connect

The service's `/api/admin/pause`, `/api/admin/resume` and `/api/admin/next`
call the bridge's `control('pause')`, `control('resume')` and `control('next')`.
The web player's `PlayerAPI.pause()` and `resume()` emit cancellable page events
before they dispatch the command, so their completion does not confirm that
playback changed. The bridge uses the Harmony controller of the same player,
reads its active Connect device, and calls Harmony's `pause` or `resume` with that
device's ID and the option `forceRemoteAction`. Harmony sends the command with
its own authentication and applies its own restrictions; the bridge does not
extract tokens or cookies.

Harmony must report exactly one active device, and that device must be
controllable and observable. The bridge refuses to act while Harmony shows
synthetic local state, because Harmony would make that state real by
transferring playback to its local streamer. A status read through the browser
controller refuses that state too: the service then clears its observation and
reports Spotify as disconnected, with the error, so an inactive local streamer
is not shown as the current player. The bridge refuses to dispatch when the
active device is ambiguous, and it reports an error when Spotify explicitly
rejects the command or when the device changes during the confirmation. It
sends one command and does not retry it on a newly selected device. It checks
the observed device and reads the active target again immediately before the
dispatch, so a device change during the first status read stops the operation
before a command is sent.

After the dispatch, the bridge reads Harmony's actual playback state for up to
eight seconds. A pause is confirmed by `paused:true` and a resume by
`paused:false`, both only once buffering has finished. An acknowledgement
without the matching state is reported as an unconfirmed operation. A
successful result includes the target `device` and the fresh `status`
observation. Without Harmony, the desktop client connected through its
debugging port calls `PlayerAPI` directly and confirms the change from the
player state it reads afterwards; the web player refuses that path.

`next` calls `PlayerAPI.skipToNext()` and returns without a confirmation.
Transport handling does not transfer playback, change the volume or touch the
audio hardware.

These three commands are the low-level path, without the checks made by
`setPaused` and `skip` below. They do not take the caller's expected occurrence
or device, so the bridge does not refuse a command whose decision was taken on
an older observation. On the desktop client, `control('pause')` and
`control('resume')` call `PlayerAPI` without `desktopTarget`, so they do not
check the active device or a transfer in progress. `control('next')` has no
device target and no
restriction check in any mode. The stage sends `playback` and `skip`, and
`test_native_direct_control_and_next_keep_their_existing_paths` in
`booth/service/test_spotify_bridge.py` keeps the low-level paths as they are.
When the occurrence and the device matter, use `/api/admin/playback` and
`/api/admin/skip` with `expectedCurrentUid` and `expectedDeviceId`.

### Explicit playback state with caller preconditions

`setPaused(paused, expectedCurrentUid, expectedDeviceId)` sets the requested
pause state, and only for the occurrence and the device given by the caller.
Python exposes it as
`set_paused(paused, expected_current_uid, expected_device_id)`, called under
the client's shared lock. All three arguments are required: `paused` must be a
boolean, and both IDs must be strings that are not blank.

Before the dispatch, the bridge requires Harmony's actual state with an
explicit pause boolean and a valid clock, without buffering. Exactly one device
must be active, controllable and observable, and its ID must match both the
caller's ID and the ID in the status observation. The bridge then reads the
status again, reads the active device once more, and checks the current
occurrence of the internal queue synchronously. That last check catches a track
change that happened while the device read was pending. When the player does
not offer its internal queue (`player._queue.getInternalQueue`), the bridge
rejects the operation before the dispatch.

When the latest actual pause state already matches the request, the operation
passes the same checks and returns a no-op with the fresh status. Otherwise it
sends one targeted `pause` or `resume` and observes the same occurrence and
device for up to eight seconds. Buffering may start and end during the
confirmation; success requires the requested pause state, a valid clock and
finished buffering.

Success returns `{ok:true, action:'setPaused', paused, changed, device, status}`.
`changed:false` means that the bridge did not send a command, because the state
already matched. An error contains `dispatched:false` when it happened before
the command was admitted, and `dispatched:true` once the command may have been
sent, as after a lost acknowledgement or an unconfirmed timeout. The Python
wrapper keeps the flag and does not retry. The method does not toggle and does
not fall back to an untargeted command; a new action starts from a new
observation and a new decision.

### The desktop client's player core

The page of the desktop client (`xpui.app.spotify.com`) does not have a Harmony
controller. Its PlayerAPI and its queue send each command to the client's
player core, the `spotify.player.esperanto.proto.ContextPlayer` service behind
`player._contextPlayer`. The core applies a command to the active Connect
device, this computer or a remote one, and PlayerAPI's state shows that
device's playback, with its occurrence UIDs, restrictions and playback ID. The
following was read from the running client without sending a command:

- `PlayerAPI.pause`, `resume`, `skipToNext` and `skipToPrevious` call the
  core's `Pause`, `Resume`, `SkipNext` and `SkipPrev`, and
  `PlayerAPI.addToQueue` and `reorderQueue` end in its `AddToQueue` and
  `SetQueue`. These messages do not contain a device ID. Their `options`
  (`CommandOptions`) contain `onlyForLocalDevice`, which is false unless a
  caller sets it, and Spotify's own code does not set it.
- Spotify's own Pause, Next and Previous buttons and its Add to queue menu item
  call the same PlayerAPI object, resolved from the same registry, and they
  stay enabled while the page shows "Playing on" a remote device.
- While a tablet played, `PlayerAPI.getState()` showed the tablet's track with
  the occurrence UID observed by the service, and the tablet's restrictions.
- The core answers each command with `{error, reasons}`: `error` 0 is OK, and
  1, 2 and 3 are FORBIDDEN, NOT_FOUND and CONFLICT. PlayerAPI's transport
  methods throw on an error other than an `already_paused` refusal, and its
  queue methods drop the answer.

An addition through `PlayerAPI.addToQueue` on the desktop client, made by the
live DJ while this computer was the active device, appeared in `getQueue()` as
occurrence `q0` and then played as that occurrence.

The bridge's desktop path therefore sends every queue and transport command to
the active device that `desktopTarget` reads from
`ConnectDevicesAPI.getConnectState()`. When every device in its list is
inactive, the core marks its own device active; it sets `connectionStatus` to
`connected` only while a remote device is active, and lists a transfer in
progress as `connectingDevice`. `desktopTarget` requires an active device with an ID that is
not disabled, refuses while a transfer is in progress, and refuses a remote
device unless the status is `connected`. Its ID must equal the caller's
`expectedDeviceId`.

`setPaused` and `skip` call `PlayerAPI.pause`, `resume`, `skipToNext` and
`skipToPrevious`. Status there comes from PlayerAPI (`playbackState.source` is
`player-api`). The last synchronous check of the occurrence reads
`PlayerAPI.getState().item`, and the player's own restrictions apply:
`canPause`, `canResume` and `canSkipNext`, and for previous either
`canSkipPrevious`, or `canSeek` once the track has played for 3 seconds.
PlayerAPI first emits its cancellable UI event, and a cancelled command is
reported as unconfirmed.

A queue addition sends the core's `AddToQueue` with the track's URI through
`player._contextPlayer.addToQueue`; Spotify's own Add to queue sends the same
message for one track. A reorder or a move sends `SetQueue` with the complete
next and previous tracks and the observed queue revision through
`player._contextPlayer.setQueue`. The bridge waits for the core's answer, and
any answer other than error 0 is reported as a sent command that the core did
not accept (`dispatched:true`). The bridge reads the core's queue
(`{queueRevision, track, nextTracks, prevTracks}`, each track inside
`contextTrack`) in the form of the web player's internal queue. It leaves out of
the explicit queue an item whose metadata has `hidden` set or that the age
restriction filter removed, as the client's own queue view does, and a reorder
sends the core's own track objects back in the new order. The restrictions
`disallowAddToQueueReasons` and `disallowSetQueueReasons` in PlayerAPI's state
apply.

The checks before the dispatch, the single dispatch, the `dispatched` flag and
the confirmation by actual state are the same as on the Harmony path. The web
player refuses transport and queue commands without Harmony.

A confirmed skip reports in `transport` which state confirmed it: `harmony`, or
`desktop` for the state shown by the desktop client's PlayerAPI. The service
accepts a `player-api` status for a skip only when the result's `transport` is
`desktop` and the service is connected through Spotify's own debugging endpoint
(`mode` is `native`); every other skip must be confirmed by Harmony's state.

The core's commands also accept `onlyForPlaybackId`, which Spotify's own seek
sets to the playback ID of PlayerAPI's state, so that the core applies the seek
only to that playback. The bridge does not set it, because the core's handling
of the option in pause, skip and queue commands for a remote device has not
been observed. One live command with the option would show it; the option would
then let the core itself refuse a command whose playback changed after the
bridge's last check.

### Which connection observes and writes

Each status read through the bridge contains `control`: `writes` is `desktop`,
`harmony` or `null`, and `reason` says why. The service publishes it as
`spotify.control`, together with `connection`, the client's connection (the
same as `spotify.mode`), and `observations`, the `playbackState.source` of the
last read. One connection serves both the observations and the writes: the
desktop client through its debugging endpoint, or the web player through the
browser controller.

## Reordering the explicit queue atomically

`reorderQueue(orderedQueuedUids, expectedQueuedUids, expectedCurrentUid,
expectedDeviceId)` applies the complete desired order in one revision-checked
command. Python exposes it as `reorder_queue(ordered_queued_uids, expected_queued_uids,
expected_current_uid, expected_device_id)`, under the same client lock as status
reads, searches and queue writes.

All four arguments are required. The two lists must contain unique UIDs that
are not empty, and each list must be an exact permutation of the other; the
reorder keeps every occurrence and identifies each one by its UID, not by its
URI. The expected list must equal the whole explicit queue in a fresh
observation. The current occurrence's UID and the ID of the active device must
match the expectations given by the caller before the operation goes on, and
that device must be controllable and observable. An empty queue, a queue with
one item and a queue already in the desired order return a no-op with fresh
state, after the same checks. Immediately before it returns, the no-op reads the
playback state again and checks the device, the current occurrence, the queue
revision and the full order again, so a pause that happens during the checks
is published, and the bridge does not send a queue command.

The queue code shared with the move below replaces only the visible slots of
the explicit queue, with the existing queue objects in the requested order. It
keeps hidden items, context entries, repeated context UIDs, delimiters and
their positions, as well as the current occurrence and the playback history. It
builds the new queue from Spotify's internal queue and does not reconstruct it
from the public context preview. The final checks of the current occurrence,
the device, the revision and the order, the one targeted dispatch to the queue
manager or the desktop client's core and the observed confirmation are the same
as for a single move below.

Success returns `{ok: true, action: 'reorderQueue', moved, orderedQueuedUids,
device, status}`. An error contains the same `dispatched` flag as a move's. A
stale precondition, a manual change of the queue or an unconfirmed result
requires a new observation and a new decision; the bridge, the Python client
and the service do not retry the operation.

The authenticated service endpoint is `POST /api/admin/reorder`, with the four
preconditions in its JSON body:

```json
{"orderedQueuedUids":["q-three","q-one","q-two"],"expectedQueuedUids":["q-one","q-two","q-three"],"expectedCurrentUid":"q-current","expectedDeviceId":"active-device-id"}
```

`booth/service/desk.py` reads a fresh observation and can save the plan, so
that it can be reviewed before it is applied:

```sh
python3 booth/service/desk.py front q-three --save queue-plan.json
python3 booth/service/desk.py apply queue-plan.json
```

Take the occurrence UIDs from `desk.py queue`. `order` takes the complete
desired list, and `front` moves the given occurrences to the front and keeps
the relative order of the remaining items. Applying a saved plan sends its
original preconditions once. If another person has changed the queue, the
current occurrence or the device, inspect the new observation and make a new
plan. The desk does not replay a plan after a failed or lost response.

## Moving an existing queue occurrence

`moveQueue(uid, beforeUid, expectedQueuedUids)` moves one explicit queue
occurrence to the place immediately before another. The Python client exposes
the same operation as `move_queue(uid, before_uid, expected_queued_uids)`, under
its shared lock. The operation takes three arguments, computes the desired
order from them, and runs the same guarded code as the complete reorder. It
takes the expected current occurrence and device from its own first
observation; `reorderQueue` requires the caller to supply them. The caller
supplies the complete ordered list of explicit queue UIDs from a fresh
observation. Both selected UIDs must occur exactly once; repeated recordings
with different UIDs remain separate requests. Missing or ambiguous
occurrences, identities given only by URI and a stale expected order are
rejected before the dispatch.

Spotify's own `PlayerAPI.reorderQueue(items, {before: anchor})` drops the
promise returned by its queue manager. The bridge therefore awaits that
manager's `setInternalPlayerQueue({revision, next_items, previous_items}, deviceId,
{ignoreRevision: false})` directly. It supplies the observed active device and
keeps the normal revision check. When the manager does not offer this method,
the operation fails, and the bridge does not fall back to an untargeted
command. The desktop client's PlayerAPI drops its core's answer in the same
way, and there the bridge awaits the core's `SetQueue` with the revision
([The desktop client's player core](#the-desktop-clients-player-core)).

The move reuses the full internal queue objects and changes only their order.
It keeps the current playback, the previous items, the context tracks, repeated
context UIDs and delimiters. The public status contains only a short context
preview, and the bridge does not use it to reconstruct the internal queue.
Immediately before sending, the bridge reads the current occurrence, the active
device, the queue revision and the complete internal order again, and the
device must still be controllable and observable. Synthetic state, a
restriction or a concurrent change cancels the dispatch.

The bridge sends exactly one targeted command. After its acknowledgement, the
bridge observes for up to eight seconds until the explicit UIDs appear in the
desired order and the complete internal sequence matches, with the current
occurrence, the history and the device unchanged. Success returns
`{ok: true, action: 'moveQueue', moved, device, status}`, and the result also
contains `uid` and `beforeUid`; the service publishes the fresh `status`. An
order that is already satisfied returns `moved: false` without a command. An
error contains `dispatched: false` when it happened before a command and
`dispatched: true` once the dispatch may have happened; the Python wrapper
keeps that flag in `SpotifyError`. A failure of the bootstrap or of encoding
the arguments means that the command was not sent, and a response lost after
the method was evaluated leaves the outcome uncertain. The bridge does not
retry after a timeout or a concurrent change.

The authenticated service endpoint is `POST /api/admin/move`; `djctl move`
accepts the same JSON body through `--json` or `--file`:

```json
{"uid":"q-new","beforeUid":"q-anchor","expectedQueuedUids":["q-anchor","q-middle","q-new"]}
```

Replace these example UIDs with the complete explicit order from a fresh
state, then pass the body to `python3 booth/service/djctl.py move --file move.json`.
The service reconciles the confirmed `result.status` and publishes its public
state before it responds. When the operation ends with a Spotify error,
including an unconfirmed command, the service's response includes `dispatched`;
a caller inspects fresh state and does not replay the command.

## Confirming a new queue addition

The bridge's `enqueue(uri, operationId)` is exposed in Python as
`SpotifyClient.enqueue(uri, request_id)`. The bridge keeps each operation's
outcome under its ID and returns the kept outcome when it is called again with
the same ID. An outcome with `dispatched:false` is dropped, so that the same
ID can be sent again. The bridge keeps the outcomes of the 500 most recent IDs,
and they stay in the page when a new bridge version replaces the old one. The
request service uses the saved request's UUID as the ID. The Python client
holds its lock from the dispatch through the acknowledgement and the
confirmation, so queue writes do not overlap.

In the web player, the bridge awaits the queue manager's
`addToQueue([uri], deviceId)`. Spotify's public `PlayerAPI.addToQueue` passes
the call to an asynchronous queue wrapper that drops the manager's promise and
leaves out the device, and without a device Harmony can choose its local
streamer. The bridge supplies the observed standalone device and awaits the
manager, so it gets the actual result of the command. In the desktop client,
the bridge awaits the core's `AddToQueue`, which the core applies to the active
device ([The desktop client's player core](#the-desktop-clients-player-core)).

Before the dispatch, the bridge requires the actual playback state (Harmony's
in the web player, PlayerAPI's in the desktop client), a known UID for the
current occurrence, a complete explicit queue, and one active device: in the
web player one that is both controllable and observable, in the desktop client
the device given by `desktopTarget`. A browser controller must target a
standalone device. The bridge compares the actual current occurrence and the
observed device, reads the active target again, and then, immediately before
the manager call, synchronously checks the internal current occurrence, the
order of the explicit queue and the restrictions on additions. Synthetic
state, a changed observation, a missing targeted method or a restriction
returns `dispatched:false`; the bridge does not fall back to the public
wrapper.

After the one targeted call completes, the confirmation continues on the same
actual device for up to six seconds. Success requires either a higher count of
the requested recording in the queue with exactly one new queued UID, or a new
known current UID for that recording that was not in the initial queue. So the
recording that was already playing does not confirm its own new request, and
two new UIDs at once leave the addition unconfirmed. Success returns
`{queued:true, uri, requestId, uid}`.

An explicit false acknowledgement, a rejected promise, a lost response, a
malformed observation, a device change or a confirmation timeout returns
`dispatched:true`, and the bridge keeps that outcome under the operation's ID.
The Python wrapper also treats a malformed success object or a missing
occurrence UID as uncertain. After any of these outcomes, a new command needs a
fresh observation and an operator's decision first.

### Recovering an uncertain request that is missing from Spotify

Keep the original saved request and the operation's kept outcome as they are.
Repeating the same operation ID returns the kept result. A new service request
for the same recording can also return the existing request, because the
service looks up an active request with the same URI before it creates a new
one.

When one operator alone controls the queue, that operator can decide on a new
addition in these steps:

1. Read a fresh observation of the actual current track and device, the
   complete internal queue of upcoming items, all previous items retained by
   Spotify, and the track observations kept by the service. Look for the exact
   requested URI. The public context preview is truncated, so read the
   complete queue with `player._queue.getInternalQueue()`: `next_items` and
   `previous_items` in the web player, `nextTracks` and `prevTracks` in the
   desktop client. A disconnected or synthetic observation does not show
   that the item is absent.
2. If the requested occurrence is present, let the service's ordinary
   observation reconcile its UID with the request. If the item is absent and
   the operator decides to add it, choose one new operation ID for this
   addition, tied to the saved request.
3. Call `SpotifyClient.enqueue` exactly once with that new operation ID. Leave
   the original request's UUID, its database row and its kept result as they
   are.
4. Check the returned UID in the actual playback and queue state, and check
   that the service's ordinary observation attaches it to the original
   uncertain request. After a lost, rejected or unconfirmed result, go back to
   step 1; do not send the addition again, and do not try one operation ID
   after another.

After these steps, run the addition from the repository root:

```sh
python3 - 'spotify:track:TRACK_ID' 'assessed-REQUEST_ID-1' <<'PY'
import json
import sys
from booth.service.spotify_native import SpotifyClient

client = SpotifyClient()
try:
    print(json.dumps(client.enqueue(sys.argv[1], sys.argv[2]), ensure_ascii=False))
finally:
    client.close()
PY
```

Replace both placeholders with the verified URI and the operation ID chosen for
this one addition. The command goes through `SpotifyClient`, and the service's
ordinary request reconciliation attaches the new occurrence to the request, so
the database and the cache are left as they are.

## Playback clock

When Harmony supplies a complete clock for the current track, its `position`
and `timestamp` take precedence over the page's normalized or optimistic
fields. Positions and timestamps are in milliseconds. A paused position holds,
including a valid zero at the beginning of a track. Elapsed time is added only
while the track plays and is not buffering. A missing duration does not force
an otherwise valid position to zero. Harmony's raw current track also gives the
identity when the page still shows an older track. The page's metadata is
reused for the same URI, and the page's clock fields are used only when the
queue occurrence UIDs match as well, wherever both UIDs are known. So when the
same recording plays again, its new occurrence does not reuse the previous
occurrence's clock.

`status.playbackState` contains the clock's `source`, separate `paused` and
`buffering` flags, `clockValid`, the position without extrapolation
(`positionMs`), `sourceTimestamp`, and the current `device`. `observedAt` is
the time of the read. While playback is paused, `sourceTimestamp` can stay the
same over later reads, and those reads correctly report the same held
position. `nowPlaying` also contains separate `paused` and `buffering` flags,
and the stage reads its computed `progressMs`.

`nowPlaying.clockValid` and `playbackState.clockValid` are true only when the
clock has a real anchor. The position must be finite and not negative, and an
actual zero counts. While the track plays, the clock also needs a finite
positive source timestamp at most 1,000 milliseconds ahead of `observedAt`,
and the clock stops being valid when the progress reaches a known duration. A
position that is explicitly paused or buffering can be valid without a
timestamp, because a held position is not extrapolated. The default values
that fill in a missing position (zero) and a missing timestamp (the time of
the read) do not make a clock valid. A reader holds the position while
`clockValid` is false. The bridge does not impose a freshness deadline:
karaoke computes its deadline as the actual Spotify `observedAt` plus 10,000
milliseconds.

In its main loop, the party service reads Spotify and publishes its public
state, and it waits 2.5 seconds between rounds. A verified transport response
applies its fresh `status` through the same request reconciliation and
publishes `/api/state` and `state.json` before the service returns the
response. A poll that started before the command does not replace the newer
observation. When the acknowledgement of a `next` does not contain a status,
the service reads Spotify once more and returns the acknowledgement as its
response.

## Verification and deployment

```sh
python3 -m unittest discover -s booth/service -p test_spotify_bridge.py -v
PYTHONPATH=$(python3 booth/service/deps.py) python3 -m unittest discover -s booth/service -p test_spotify_native.py -v
node --check booth/service/spotify_bridge.js
```

The tests run the real bridge in Node against isolated fixtures of PlayerAPI
and Connect. They cover the dispatch to the exact target, held and zero
positions, buffering, false acknowledgements, device changes, the refusal of
synthetic local state, the desktop client's path, and queue operation IDs kept
across a new bridge version. The fixtures for the explicit
pause state cover the checks of the caller's IDs, missing pause flags, invalid
clocks and clocks in the future, no-ops that return a fresh observation,
changes of the current occurrence or the device during the operation, the
single dispatch and unconfirmed results. The desktop client's fixtures, on the
actual `xpui.app.spotify.com` host, cover pause, resume, next, previous and
restart on a local and on a remote active device, a transfer in progress, a
remote device that the client is not connected to, mismatched devices,
occurrence changes, the player's restrictions and a cancelled command. With a
fixture of the client's core and its queue form, they also cover queue
additions, reorders and moves through the core, its refusals and missing
confirmations, and changes of the device, the queue or the revision before the
dispatch. The fixtures for queue moves
also cover repeated recordings, the validation of the UIDs and the anchor,
reorders as one permutation, the required preconditions on the current
occurrence and the device, stale revisions and orders, concurrent changes, the
retention of the full context and history, no-ops and unconfirmed commands. The
Python fixtures also check that arguments and errors pass through unchanged and
that calls stay serialized through the confirmation. The tests do not send
commands to a live Spotify.

Each generation of the service reads the bridge file once, when
`spotify_native` is imported (`spotify_native.BRIDGE`), and every call of
`SpotifyClient` evaluates that text in the Spotify page. The script keeps the
bridge already in the page while that bridge's version equals `bridgeVersion`
in the text. A change to `spotify_bridge.js` therefore takes effect through
`booth/service/launch.py reload`, together with the Python code of the same
commit, and only when the change also raises `bridgeVersion`; merging it into
the checkout does not change the running service. Coordinate the reload with
the live DJ. The lyrics script is read the same way (`lyrics.LYRICS_SCRIPT`),
and `test_spotify_native.py` fails when a function of the service reads a page
script. To test a candidate before it replaces the active file, run
`test_spotify_bridge.py` with `SPOTIFY_BRIDGE_PATH=/path/to/candidate.js`; the
tests read that variable, and the client sends the `spotify_bridge.js` beside
it.
