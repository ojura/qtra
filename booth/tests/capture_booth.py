"""Capture the booth as presented on a private display, with its waterfall and guest panel."""
import argparse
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


def capture(folder, acts):
    case = PartyReload()
    try:
        case.setUp()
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

        if acts:
            capture_acts(case, stage, dance, grab, folder)
        else:
            capture_lenses(case, dance, grab, folder, window)
    finally:
        case.doCleanups()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path, help="a new folder for the images")
    parser.add_argument("--acts", action="store_true", help="capture each act and two song themes instead of the lenses")
    args = parser.parse_args()
    args.folder.mkdir(parents=True, exist_ok=False)
    capture(args.folder, args.acts)
