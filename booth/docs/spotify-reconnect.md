# Restore the Spotify controller

Run the recovery helper after the desktop session or the browser has
restarted:

```sh
python3 booth/service/spotify_reconnect.py
```

The helper first checks the native Spotify debugging endpoint at port 9224.
When that endpoint is unavailable, the helper reuses the CDP daemon at port
7799 and the existing Chrome profile. When the daemon is not running, the
helper starts it from the installed `cdp-daemon` skill. If Chrome has exited,
the helper opens one regular Chrome window with the last-used existing profile
and Spotify's controller page. The helper does not create a new profile or
restart a running browser.

The final JSON reports `ok:true` only after two fresh playback observations. A
playing track must advance or change between them; a paused track can keep its
position. The result contains the current song, artist, URI, position and
controller mode. The helper writes its progress, and its diagnostics about the
connection and Chrome's consent, to stderr. The exit status is 0 for a
verified connection and 1 for a failure, whose JSON contains a `code`, an
`error` message and `details`.

The helper does not change Spotify's playback, queue or volume, the audio
route, the microphone or the output device. It reads playback through the
existing Spotify bridge's `status` method, and it releases only its own CDP
session. The party service reconnects through the same running daemon and
controller tab.

## Inspection and configuration

```sh
python3 booth/service/spotify_reconnect.py inspect
python3 booth/service/spotify_reconnect.py ensure --timeout 180
python3 booth/service/spotify_reconnect.py --skill-root /home/juraj/claude-skills/cdp-daemon
```

`inspect` reports whether the native endpoint and the daemon are available,
and the PIDs of the browser and daemon processes, without starting a process
or attaching to a page. `--data` selects the party's runtime directory; the
default is `~/.local/state/larics-dj`. During a recovery the helper holds
`spotify-reconnect.lock` in that directory, and a second invocation that finds
the lock held reports `reconnect_in_progress` and does not start another
recovery. The processes started by the helper write their logs to
`spotify-reconnect-daemon.log` and `spotify-reconnect-chrome.log` in that
directory.

To start the daemon or Chrome on the desktop, the helper takes fresh display
and session variables from the systemd user manager, and it falls back to the
environment of the newest running GNOME Shell, GNOME session or qtra host
process. It checks that the chosen display exists, and it replaces the stale
display variables of its own environment with the chosen ones. The helper
recognizes Chrome's browser process by its executable (`/proc/<pid>/exe`) and
by its parent process, because Chrome can rewrite both `argv[0]` and `comm`,
and after a session crash `pgrep -x chrome` can miss the browser.

## Setup and diagnostics

The existing Chrome profile must already be signed into Spotify and have
remote debugging enabled through `chrome://inspect`. Chrome's default profile
does not accept a debugging port from the command line, so the helper does not
pass one. The installed daemon handles Chrome's usual Allow and Restore prompts
and publishes `consent_diagnostics`, and the helper reports the daemon's
current state and the relevant recorded events. When the daemon's state is
`failed`, `no_chrome` or `disconnected`, the helper requests one reconnect and
then waits for that attempt, so Chrome does not show repeated consent dialogs.
The default timeout of 180 seconds leaves room for the daemon's consent wait of
150 seconds. When the timeout ends first, the helper leaves the attempt
running, and the attempt can be inspected or completed in the open Chrome
dialog.

The helper prepares the controller page through the daemon's `/prepare`, with
DOM readiness, and the user's selected tab stays selected. The approved
`browser-state-extension` from the installed skill must be enabled. If the
extension is missing or invalidated, the helper reports the complete
preparation error, including its kind and stage. Install or reload the
extension as the skill's `page-preparation.md` describes, then run the helper
again. The helper does not install an extension or change an extension's
permissions.

The helper reports each of the other failures with a code of its own: a missing
existing profile, an unavailable desktop, an existing daemon that does not
respond, a browser process that failed, a required Spotify sign-in, a missing
active track, an old observation and playback that does not advance. The
helper leaves a running daemon that does not respond in place, so the daemon's
other browser clients keep working. Check the reported log or the daemon's
supported diagnostics; do not start another browser or daemon beside it.

## Verification

```sh
PYTHONPATH=$(python3 booth/service/deps.py) python3 -m unittest discover -s booth/service -p test_spotify_reconnect.py -v
```

The suite runs on isolated fixtures for the processes and the controller. It
checks that the helper prefers the native endpoint, reuses an existing browser
after Chrome has rewritten the browser's process title, starts a missing daemon
and browser, handles changes of the consent state, takes fresh desktop
variables, reuses the existing profile, cleans up after a failed page
preparation and verifies playback with fresh observations. It does not start a
live browser, daemon or player, and it does not send playback commands.
