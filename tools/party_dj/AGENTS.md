# Working on the party

The party (LARICS / LYRICS) is an application of qtra: the request service and
its guest page in `tools/party_dj/`, the stage and dance modules
(`snippets/party_*.cpp`, `include/demo/`), their launcher
`tools/launch_party_stage.py`, and the DJ's desk in `virtual-dj/`. These rules
apply to every party file, on top of the repository's `AGENTS.md`.

## Deploying

- The stage runs in a qtra host, so the repository's rule holds: deploy into
  the running host and never restart it. Until `tools/agentctl.py` can start
  and recover hosts, `tools/party_dj/launch.py start` does it for the party,
  and only to recover a crashed host.
- Never deploy by restarting the party service. It reads its guest page files
  from the checkout on every request, so a page change goes live when it
  lands. The service has no live path for a change to its own Python code
  yet; when a change needs one, build it into the service instead of
  restarting it.

## Shared rules the party already has

Add a new case to the shared rule instead of fixing one box, one robot or one
act:

- every text box is fitted by `party_text::fit` (`include/demo/party_text.h`);
- a name tag is placed against the outline its robot drew in the same frame
  (`party_scene::placeTag`);
- an act publishes its text areas with its marks, from the same boxes it draws
  them with, and visiting performers keep clear of them.

## Module code

- **Executors:** the stage and dance modules build widgets and run under `gui`.
- **Teardown:** `cutConnectionsInto` (`snippets/party_stage.cpp`) cuts every
  connection into an object; call it first in the destructor of any party
  object whose children's signals reach its members.
- **Shared registries:** the scene, command and formation registries are named
  children of the host cube, one object per layout version
  (`include/demo/party_registry.h`). A layout change raises its layout number.

## Tests

- The stage fixture fills freed memory with a pattern by default
  (`poison_freed=True` in `tests/test_party_stage.py`).
- While developing or testing, never send real playback or queue commands to
  Spotify; the user tests those. Running the party as its DJ follows
  `virtual-dj/PLAYBOOK.md`.

## Stage, desk and guest page style

Elegant and playful, rich in meaning rather than decorative: no pills, no
eyebrow labels, no "·" separators, no italics, little emoji. A standalone name
tag under a scene actor is not a pill.
