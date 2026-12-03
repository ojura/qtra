"""Capture the booth as presented on a private display, with its waterfall and guest panel."""
import argparse
import json
from pathlib import Path
import subprocess
import time

from PIL import Image, ImageGrab

from test_party_reload import PartyReload


def dance_origin(case, window):
    """Translate the lens box from the dance widget's coordinates to the Xvfb
    screen's coordinates."""
    geometry = subprocess.check_output(["xdotool", "getwindowgeometry", "--shell", window],
                                       env=case.stage.environment, text=True)
    coords = dict(line.split("=", 1) for line in geometry.splitlines())
    x, y = int(coords["X"]), int(coords["Y"])
    objects = {item["id"]: item for item in case.client.request("object.list")}
    widget = next(item for item in objects.values() if item["objectName"] == "partyDance")
    while widget["objectName"] != "mainWindow":
        x += case.client.request("object.get", {"id": widget["id"], "property": "x"})
        y += case.client.request("object.get", {"id": widget["id"], "property": "y"})
        widget = objects[widget["parentId"]]
    return x, y


def capture_acts(case, stage, dance, grab, folder):
    def visible(act):
        fades = case.run_module(stage, "gui", status=True)["sceneDepth"]["fades"]
        return fades.get("dance.act." + act, {}).get("shown") == 1

    for act in case.run_module(dance, "gui", status=True)["availableActs"]:
        case.run_module(dance, "gui", act=act)
        case.stage.eventually(lambda: visible(act), f"{act} did not fade in")
        grab().save(folder / f"{act}.png")
    for theme, title in [("bottles", "Volim piti"), ("dandelion", "Maslačak")]:
        case.stage.state["nowPlaying"]["title"] = title
        case.stage.write_state()
        case.run_module(dance, "gui", act="disco")
        case.stage.eventually(lambda: visible("disco") and case.run_module(dance, "gui", status=True)["theme"] == theme,
                              f"{theme} did not appear")
        grab().save(folder / f"{theme}.png")


def capture_lenses(case, dance, grab, folder, window):
    case.run_module(dance, "gui", act="matrix", lensZoom=True)
    x, y = dance_origin(case, window)
    frames = {}
    tile_w, tile_h, pad = 800, 300, 3
    deadline = time.monotonic() + 180
    while time.monotonic() < deadline:
        board = case.run_module(dance, "gui", status=True)["matrix"]
        focus = board["focus"]
        i = focus["flow"]
        if (not board["layoutPending"] and not board["overlaps"] and i == focus["lensFlow"]
                and i >= 0 and i not in frames and focus["lens"] > .99):
            image = grab()
            after = case.run_module(dance, "gui", status=True)["matrix"]["focus"]
            if after["changes"] != focus["changes"] or after["lens"] <= .99 or after["box"] != focus["box"]:
                continue
            left, top, w, h = focus["box"]
            bounds = (x + left, y + top, x + left + w, y + top + h)
            if not (0 <= bounds[0] < bounds[2] <= image.width and 0 <= bounds[1] < bounds[3] <= image.height):
                raise ValueError(f"lens {i} outside display: {bounds}, {image.size}")
            image.save(folder / f"flow-{i}.png")
            crop = image.crop(bounds)
            crop.thumbnail((tile_w, tile_h), Image.Resampling.LANCZOS)
            frames[i] = crop
            if len(frames) == len(board["flows"]):
                break
        time.sleep(.1)
    else:
        raise RuntimeError(f"board tour did not show every flow: captured {sorted(frames)}")
    pitch_x, pitch_y = tile_w + 2 * pad, tile_h + 2 * pad
    montage = Image.new("RGB", (pitch_x * 2, pitch_y * ((len(frames) + 1) // 2)), "#181818")
    for n, i in enumerate(sorted(frames)):
        crop = frames[i]
        montage.paste(crop, ((n % 2) * pitch_x + (pitch_x - crop.width) // 2,
                             (n // 2) * pitch_y + (pitch_y - crop.height) // 2))
    montage.save(folder / "lenses.png")
    print(f"Captured {len(frames)} flows with the waterfall active: {folder}/lenses.png")


def orbit_covers(base):
    """Serve a cover for each song of the orbits' preview: a gradient with a
    ring, in a colour of its own, so the planets differ from each other."""
    from io import BytesIO
    from PIL import ImageDraw
    covers = {}
    for index in range(10):
        image = Image.new("RGB", (300, 300))
        draw = ImageDraw.Draw(image)
        for y in range(300):
            draw.line([(0, y), (300, y)], fill=((index * 53 + y // 2) % 256, (index * 97 + 120 - y // 3) % 256, (index * 31 + y) % 256))
        draw.ellipse([60, 60, 240, 240], outline=(255, 255, 255), width=12)
        data = BytesIO()
        image.save(data, "PNG")
        covers[f"/cover/orbit-{index}.png"] = data.getvalue()
    return covers, [f"{base}/cover/orbit-{index}.png" for index in range(10)]


def orbit_state(case, covers):
    """Put a playing song, seven songs in the queue, a guest's request on its
    way and an uncertain request of the DJ in the fixture's state, with the
    orbits' bit in the scene's effects (booth/plugins/scene-effects.json)."""
    effects = json.loads((Path(__file__).resolve().parents[1] / "plugins/scene-effects.json").read_text(encoding="utf-8"))["effects"]
    case.stage.state["scene"]["effect"] = 1 << [effect["action"] for effect in effects].index("actionSongOrbits")
    now = int(time.time() * 1000)
    case.stage.state["nowPlaying"].update(uid="orbit-now", uri="spotify:track:orbit-now", artUrl=covers[0], durationMs=240000,
                                          progressMs=150000, observedAt=now, clockValid=True, playing=True)
    titles = ["Life Ain't A Game", "Stop the Rock", "Get Low", "Keep Hope Alive", "Jump Around", "Under My Wheels", "Who Am I"]
    queue = [{"uid": f"orbit-{i}", "uri": f"spotify:track:orbit-{i}", "title": title, "artist": "LARICS house band",
              "durationMs": 180000 + 40000 * (i % 4), "artUrl": covers[i + 1], "status": "queued"} for i, title in enumerate(titles)]
    queue.append({"id": "orbit-request", "uri": "spotify:track:orbit-request", "title": "Neki Dječaci", "artist": "Prljavo Kazalište",
                  "durationMs": 276000, "artUrl": covers[8], "status": "pending", "requestedBy": "Gost",
                  "dedication": "za Juraja od Lobela"})
    queue.append({"id": "orbit-uncertain", "uri": "spotify:track:orbit-uncertain", "title": "Gangsters", "artist": "The Specials",
                  "durationMs": 170000, "artUrl": covers[9], "status": "uncertain", "requestedBy": "DJ"})
    case.stage.state["queue"] = queue
    case.stage.state["spotify"] = {"connected": True, "observedAt": now}
    case.stage.write_state()
    case.stage.keep_spotify_observed()


def capture_orbits(case, stage, orbits, grab, folder):
    """Capture the song orbits over the booth, with and without the lyrics
    card, and after the guest's request has entered the queue. The party
    state switches the orbits on (orbit_state)."""
    case.stage.eventually(lambda: case.run_module(orbits, "render", status=True)["covers"]["held"] >= 10
                          and case.run_module(orbits, "render", status=True)["shown"] == 1, "the orbits did not come up", seconds=60)
    grab().save(folder / "orbits.png")
    case.run_module(stage, "gui", lyricsMode=True)
    case.stage.eventually(lambda: case.run_module(stage, "gui", status=True)["karaoke"]["cardShown"], "the lyrics card did not open")
    time.sleep(1)
    grab().save(folder / "orbits-lyrics.png")
    case.run_module(stage, "gui", lyricsMode=False)
    request = next(entry for entry in case.stage.state["queue"] if entry.get("id") == "orbit-request")
    request.update(status="queued", uid="orbit-request-uid")
    case.stage.state["queue"].insert(2, case.stage.state["queue"].pop(case.stage.state["queue"].index(request)))
    case.stage.write_state()
    case.stage.eventually(lambda: any(p["key"] == "orbit-request-uid" and p["moveProgress"] == 1
                                      for p in case.run_module(orbits, "render", status=True)["planets"]),
                          "the request did not enter its orbit")
    grab().save(folder / "orbits-queued.png")
    print(f"Captured the song orbits: {folder}")


def capture(folder, acts, orbits=False):
    case = PartyReload()
    try:
        case.setUp()
        if orbits:
            covers, urls = orbit_covers(f"http://127.0.0.1:{case.stage.server.server_port}")
            case.stage.server.covers.update(covers)
            orbit_state(case, urls)
        modules = case.up_for_preview()
        stage = modules["agent_snippet_party_stage.so"]["id"]
        dance = modules["agent_snippet_party_dance.so"]["id"]
        case.run_module(stage, "gui", fullscreen=True, panel=True)
        env = case.stage.environment
        window = subprocess.check_output(["xdotool", "search", "--onlyvisible", "--pid", str(case.stage.process.pid),
                                          "--name", "LARICS"], env=env, text=True).splitlines()[-1]
        subprocess.run(["xdotool", "windowsize", "--sync", window, "100%", "100%"], env=env, check=True)

        def grab():
            # QWidget.grab() repaints the widget, so read the frame presented by the private X server.
            return ImageGrab.grab(xdisplay=env["DISPLAY"])

        if orbits:
            capture_orbits(case, stage, modules["agent_snippet_song_orbits.so"]["id"], grab, folder)
        elif acts:
            capture_acts(case, stage, dance, grab, folder)
        else:
            capture_lenses(case, dance, grab, folder, window)
    finally:
        case.doCleanups()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="a new folder for the images")
    parser.add_argument("--acts", action="store_true", help="capture each act and two song themes instead of the lenses")
    parser.add_argument("--orbits", action="store_true", help="capture the song orbits with a queue and a guest's request")
    args = parser.parse_args()
    args.folder.mkdir(parents=True, exist_ok=False)
    capture(args.folder, args.acts, args.orbits)
