"""The checks of a host before and after a change (tools/host_state.py), on
readings written here, so every rule is tried without a host. The same checks
on a private host, through agentctl's reload and up, are in
tests/test_module_reload.py (HostChecks)."""

from __future__ import annotations

import copy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

import host_state  # noqa: E402
from host_state import Comparison, Watch, keep_from  # noqa: E402


def module(module_id: str, name: str, **fields) -> dict:
    found = {"id": module_id, "kind": "snippet", "name": name, "path": f"/m/{name}-{module_id}.so",
             "admittedBy": "interface", "declaredExecutor": "gui", "lastExecutor": "gui",
             "hadSuccessfulRun": True, "hadAttemptedRun": True}
    found.update(fields)
    return found


def entry(address: str, *owners: str, **fields) -> dict:
    found = {"entry": address, "symbol": f"f{address}", "object": "/host", "offset": address, "size": 10,
             "state": "replacement" if owners else "original", "liveBindings": len(owners),
             "bindings": [{"id": str(100 + i), "owner": owner} for i, owner in enumerate(owners)],
             "selectedOwner": owners[-1] if owners else None, "mappingLeftWritable": False}
    found.update(fields)
    return found


def reading(modules: list[dict], entries: list[dict], *, index: list[dict] | None = None,
            answers: list[dict] | None = None, objects: dict | None = None, pid: int = 7) -> dict:
    installed: dict[str, str] = {}
    for each in modules:
        installed[each["name"]] = each["id"]
    return {"errors": {}, "hello": {"pid": pid, "name": "host", "buildId": "b", "trapGateways": {"trapsTaken": 1}},
            "modules": modules, "entries": entries, "index": index or [], "installed": installed,
            "objects": objects or {}, "answers": answers or []}


NO_KEEP = {"objects": [], "requests": []}


def replaced(old: str, new: str, name: str, mode: str = "release-first") -> dict:
    return {"new": new, "old": old, "name": name, "replaced": True, "mode": mode, "installed": True,
            "handedOver": {"key": f"{name}/handover", "writer": old, "record": {"value": "v"}}, "note": None}


def outcomes(comparison: Comparison) -> dict[str, dict]:
    return dict(comparison.all())


class Readings(unittest.TestCase):
    def setUp(self) -> None:
        self.before = reading([module("1", "a"), module("2", "b")], [entry("0x10", "1"), entry("0x20", "2")])

    def after_reload_of_a(self) -> dict:
        after = copy.deepcopy(self.before)
        after["modules"].append(module("3", "a"))
        after["installed"]["a"] = "3"
        after["entries"][0] = entry("0x10", "3", threadsAtInstall=4, write={"heldMicroseconds": 9})
        return after

    def test_a_reload_that_keeps_everything_else_passes(self) -> None:
        found = outcomes(Comparison(self.before, self.after_reload_of_a(), [replaced("1", "3", "a")], NO_KEEP,
                                    False, None))
        for name in ("host", "stayed", "successor:a", "patch.entries", "shared.index"):
            self.assertEqual(found[name]["outcome"], "passed", (name, found[name]))
        self.assertEqual(found["patch.entries"]["changedByTheChange"], 1)

    def test_a_module_that_stayed_and_changed_fails_with_both_values(self) -> None:
        after = self.after_reload_of_a()
        after["modules"][1]["lastExecutor"] = "render"
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["stayed"]["outcome"], "failed")
        self.assertEqual(found["stayed"]["differences"],
                         [{"module": "2", "name": "b", "field": "lastExecutor", "before": "gui", "after": "render"}])

    def test_a_module_the_change_does_not_report_fails(self) -> None:
        after = self.after_reload_of_a()
        after["modules"].append(module("4", "stranger"))
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["stayed"]["outcome"], "failed")
        self.assertIn("does not report loading it", found["stayed"]["differences"][0]["problem"])

    def test_a_replaced_module_whose_successor_did_not_bind_fails(self) -> None:
        after = self.after_reload_of_a()
        after["entries"][0] = entry("0x10")
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")
        self.assertIn("successor holds no binding", found["patch.entries"]["differences"][0]["problem"])

    def test_another_owners_entry_that_changed_fails(self) -> None:
        after = self.after_reload_of_a()
        after["entries"][1] = entry("0x20")
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")
        fields = {d["field"] for d in found["patch.entries"]["differences"]}
        self.assertTrue({"bindings", "liveBindings", "state", "selectedOwner"} <= fields, fields)

    def test_traps_taken_may_rise_and_may_not_fall(self) -> None:
        self.before["entries"][1].update(kind="trap", trapsTaken=5)
        after = self.after_reload_of_a()
        after["entries"][1]["trapsTaken"] = 9
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "passed", found["patch.entries"])
        after["entries"][1]["trapsTaken"] = 2
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")

    def test_an_entry_bound_by_a_module_that_stayed_fails_and_one_by_a_new_module_passes(self) -> None:
        after = self.after_reload_of_a()
        after["entries"].append(entry("0x30", "3"))
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "passed", found["patch.entries"])
        after["entries"].append(entry("0x40", "2"))
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")

    def test_a_coordinated_replacement_may_keep_its_predecessors_binding(self) -> None:
        after = self.after_reload_of_a()
        after["entries"][0] = copy.deepcopy(self.before["entries"][0])
        after["modules"][2]["hadSuccessfulRun"] = False
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a", mode="coordinated")], NO_KEEP,
                                    False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "passed", found["patch.entries"])
        self.assertEqual(found["successor:a"]["outcome"], "passed", found["successor:a"])

    def test_a_successor_that_is_not_installed_or_ran_elsewhere_fails(self) -> None:
        after = self.after_reload_of_a()
        after["installed"]["a"] = "1"
        after["modules"][2]["lastExecutor"] = "render"
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["successor:a"]["outcome"], "failed")
        self.assertEqual({d["field"] for d in found["successor:a"]["differences"]}, {"installed generation", "executor"})

    def test_a_split_fails_unless_allowed_and_a_join_left_behind_fails(self) -> None:
        index = [{"object": "counter", "identity": "i1", "joiners": ["/m/a-1.so", "/m/b-2.so"], "unrecorded": False}]
        self.before["index"] = index
        after = self.after_reload_of_a()
        after["index"] = [{"object": "counter", "identity": "i1", "joiners": ["/m/b-2.so"], "unrecorded": False},
                          {"object": "counter", "identity": "i2", "joiners": ["/m/a-3.so"], "unrecorded": False}]
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["shared.index"]["outcome"], "failed")
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, True, None))
        self.assertEqual(found["shared.index"]["outcome"], "passed", found["shared.index"])
        # The old identity's last joiner left and its object stayed.
        after["index"] = [{"object": "counter", "identity": "i1", "joiners": [], "unrecorded": False},
                          {"object": "counter", "identity": "i2", "joiners": ["/m/a-3.so", "/m/b-2.so"],
                           "unrecorded": False}]
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, True, None))
        self.assertEqual(found["shared.index"]["outcome"], "failed")
        self.assertEqual(found["shared.index"]["differences"][0]["identity"], "i1")
        self.assertIn("no module joins it", found["shared.index"]["differences"][0]["problem"])
        after["index"] = [{"object": "counter", "identity": "i1", "joiners": ["/m/a-1.so", "/m/b-2.so", "/m/a-3.so"],
                           "unrecorded": False}]
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["shared.index"]["outcome"], "failed")
        self.assertIn("not the installed one", found["shared.index"]["differences"][0]["problem"])

    def test_after_a_coordinated_replacement_the_successor_holds_its_predecessors_joins(self) -> None:
        index = [{"object": "counter", "identity": "i1", "joiners": ["/m/a-1.so"], "unrecorded": False}]
        self.before["index"] = index
        after = self.after_reload_of_a()
        after["entries"][0] = copy.deepcopy(self.before["entries"][0])
        after["modules"][2].update(runtimePath="/m/a-1.so", hadSuccessfulRun=False)
        after["index"] = copy.deepcopy(index)
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a", mode="coordinated")], NO_KEEP,
                                    False, None))
        self.assertEqual(found["shared.index"]["outcome"], "passed", found["shared.index"])

    def test_another_host_process_fails(self) -> None:
        after = self.after_reload_of_a()
        after["hello"]["pid"] = 8
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], NO_KEEP, False, None))
        self.assertEqual(found["host"]["differences"][0]["field"], "pid")


class ApplicationFields(unittest.TestCase):
    KEEP = keep_from({"keep": {"objects": ["port", "port/engine"], "requests": [
        {"module": "a", "request": {"status": True},
         "fields": {"lens": "equal", "steps": "rising", "clock": "changes", "avoids.*": "equal"}}]}})

    def readings(self, low: dict, high: dict, objects=({}, {})) -> tuple[dict, dict]:
        before = reading([module("1", "a")], [], answers=[{"module": "1", "answer": low}], objects=objects[0])
        after = reading([module("1", "a")], [], answers=[{"module": "1", "answer": high}], objects=objects[1])
        return before, after

    def test_each_rule(self) -> None:
        before, after = self.readings({"lens": True, "steps": 4, "clock": 1, "avoids": {"x": ["text"], "y": [1]}},
                                      {"lens": False, "steps": 3, "clock": 2, "avoids": {"x": ["text"], "z": [2]}})
        found = outcomes(Comparison(before, after, [], self.KEEP, False, None))
        self.assertEqual(found["a#lens"]["outcome"], "failed")
        self.assertEqual(found["a#lens"]["differences"], [{"field": "lens", "before": True, "after": False}])
        self.assertEqual(found["a#steps"]["outcome"], "failed")
        self.assertEqual(found["a#steps"]["differences"][0]["why"], "fell")
        self.assertEqual(found["a#clock"]["outcome"], "passed")
        self.assertEqual(found["a#clock"]["differences"], [{"field": "clock", "before": 1, "after": 2}])
        self.assertEqual(found["a#avoids.*"]["outcome"], "passed")
        self.assertEqual(found["a#avoids.*"]["compared"], 1)
        self.assertEqual(found["a#avoids.*"]["inOneAnswerOnly"], ["avoids.y", "avoids.z"])

    def test_a_count_that_rose_or_stayed_passes_and_a_missing_one_fails(self) -> None:
        before, after = self.readings({"steps": "4", "lens": 1}, {"steps": 9, "lens": 1})
        found = outcomes(Comparison(before, after, [], self.KEEP, False, None))
        self.assertEqual(found["a#steps"]["outcome"], "passed")
        before, after = self.readings({"steps": 4}, {})
        found = outcomes(Comparison(before, after, [], self.KEEP, False, None))
        self.assertEqual(found["a#steps"]["outcome"], "failed")
        self.assertEqual(found["a#lens"]["outcome"], "passed")
        self.assertEqual(found["a#avoids.*"]["outcome"], "not compared")

    def test_a_field_an_older_generation_did_not_report_is_not_compared(self) -> None:
        before, after = self.readings({"steps": 4}, {"steps": 4, "lens": True})
        found = outcomes(Comparison(before, after, [], self.KEEP, False, None))
        self.assertEqual(found["a#lens"]["outcome"], "not compared")
        self.assertEqual(found["a#lens"]["after"], True)

    def test_a_module_absent_before_is_not_compared_and_absent_after_fails(self) -> None:
        before, after = self.readings({"lens": 1}, {"lens": 1})
        before["answers"] = [{"absent": "no generation of a is installed"}]
        self.assertEqual(outcomes(Comparison(before, after, [], self.KEEP, False, None))["a#lens"]["outcome"],
                         "not compared")
        before, after = self.readings({"lens": 1}, {"lens": 1})
        after["answers"] = [{"absent": "no generation of a is installed"}]
        self.assertEqual(outcomes(Comparison(before, after, [], self.KEEP, False, None))["a#lens"]["outcome"],
                         "failed")

    def test_objects_keep_their_id_and_address(self) -> None:
        port = {"id": "5", "address": "0x1", "class": "QObject"}
        before, after = self.readings({}, {}, ({"port": port, "port/engine": {"id": "6", "address": "0x2"}},
                                               {"port": port, "port/engine": {"id": "9", "address": "0x3"}}))
        found = outcomes(Comparison(before, after, [], self.KEEP, False, None))
        self.assertEqual(found["object:port"]["outcome"], "passed")
        self.assertEqual(found["object:port/engine"]["outcome"], "failed")
        self.assertEqual(found["object:port/engine"]["differences"],
                         [{"field": "id", "before": "6", "after": "9"},
                          {"field": "address", "before": "0x2", "after": "0x3"}])

    def test_an_expected_change_passes_when_it_happened_and_fails_when_it_did_not(self) -> None:
        port = {"id": "5", "address": "0x1"}
        before, after = self.readings({"lens": 1}, {"lens": 2}, ({"port": port, "port/engine": port},
                                                                 {"port": port, "port/engine": port}))
        watch = Watch(None, self.KEEP, expect=["a#lens", "object:port"])
        for name, outcome in Comparison(before, after, [], self.KEEP, False, None).all():
            judged = watch.judged(name, outcome)
            if name == "a#lens":
                self.assertEqual(judged["outcome"], "changed as planned")
            elif name == "object:port":
                self.assertEqual(judged["outcome"], "failed")
                self.assertIn("unchanged", judged["note"])


class ManifestField(unittest.TestCase):
    def test_a_field_that_does_not_follow_the_form_is_refused(self) -> None:
        for keep in ({"objects": "port"}, {"requests": [{"module": "a", "request": {}}]},
                     {"requests": [{"module": "a", "request": {}, "fields": {"x": "same"}}]},
                     {"requests": [{"module": "a", "request": {}, "fields": {"x": "equal"}},
                                   {"module": "a", "request": {"status": True}, "fields": {"x": "equal"}}]},
                     {"object": []}):
            with self.subTest(keep=keep), self.assertRaises(ValueError):
                keep_from({"keep": keep})

    def test_an_expected_change_must_name_a_check(self) -> None:
        keep = keep_from({"keep": {"objects": ["port"]}})
        host_state.check_expected(["object:port", "patch.entries", "successor:a"], keep)
        with self.assertRaises(ValueError):
            host_state.check_expected(["object:engine"], keep)

    def test_the_booth_manifest_follows_the_form(self) -> None:
        import json
        manifest = json.loads((Path(__file__).resolve().parents[1] / "booth/stage/modules.json").read_text())
        keep = keep_from(manifest)
        self.assertTrue(keep["objects"] and keep["requests"])
        for spec in keep["requests"]:
            self.assertIn(spec["request"], ({"handover": True}, {"status": True}),
                          "a check reads a module only with a request that changes nothing (module_handover.h)")


if __name__ == "__main__":
    unittest.main()
