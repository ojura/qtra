"""These tests run the checks of a host before and after a change
(tools/host_state.py) on readings written by the tests, so every rule is tried
without a host. tests/test_module_reload.py (HostChecks) runs the same checks
on a private host, through agentctl's reload and up."""

from __future__ import annotations

import copy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

import host_state  # noqa: E402
import module_interface  # noqa: E402
from host_state import Comparison, Watch, request_key  # noqa: E402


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
            declared: dict | None = None, answers: dict | None = None, objects: dict | None = None,
            pid: int = 7) -> dict:
    """Return a reading as Watch takes it. `answers` maps a descriptor name to
    the answers of its generation, one for each declared request, in order."""
    installed: dict[str, str] = {}
    for each in modules:
        installed[each["name"]] = each["id"]
    declared = declared or {}
    keyed = {}
    for name, given in (answers or {}).items():
        for spec, answer in zip(declared[name]["requests"], given):
            keyed[(name, request_key(spec["request"]))] = {"module": installed[name], **answer}
    return {"errors": {}, "hello": {"pid": pid, "name": "host", "buildId": "b", "trapGateways": {"trapsTaken": 1}},
            "modules": modules, "entries": entries, "index": index or [], "installed": installed,
            "declared": declared, "objects": objects or {}, "answers": keyed, "sent": []}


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
        found = outcomes(Comparison(self.before, self.after_reload_of_a(), [replaced("1", "3", "a")],
                                    False, None))
        for name in ("host", "stayed", "successor:a", "patch.entries", "shared.index"):
            self.assertEqual(found[name]["outcome"], "passed", (name, found[name]))
        self.assertEqual(found["patch.entries"]["changedByTheChange"], 1)

    def test_a_module_that_stayed_and_changed_fails_with_both_values(self) -> None:
        after = self.after_reload_of_a()
        after["modules"][1]["lastExecutor"] = "render"
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["stayed"]["outcome"], "failed")
        self.assertEqual(found["stayed"]["differences"],
                         [{"module": "2", "name": "b", "field": "lastExecutor", "before": "gui", "after": "render"}])

    def test_a_module_the_change_does_not_report_fails(self) -> None:
        after = self.after_reload_of_a()
        after["modules"].append(module("4", "stranger"))
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["stayed"]["outcome"], "failed")
        self.assertIn("does not report loading it", found["stayed"]["differences"][0]["problem"])

    def test_a_replaced_module_whose_successor_did_not_bind_fails(self) -> None:
        after = self.after_reload_of_a()
        after["entries"][0] = entry("0x10")
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")
        self.assertIn("successor does not hold a binding", found["patch.entries"]["differences"][0]["problem"])

    def test_another_owners_entry_that_changed_fails(self) -> None:
        after = self.after_reload_of_a()
        after["entries"][1] = entry("0x20")
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")
        fields = {d["field"] for d in found["patch.entries"]["differences"]}
        self.assertTrue({"bindings", "liveBindings", "state", "selectedOwner"} <= fields, fields)

    def test_traps_taken_may_rise_and_may_not_fall(self) -> None:
        self.before["entries"][1].update(kind="trap", trapsTaken=5)
        after = self.after_reload_of_a()
        after["entries"][1]["trapsTaken"] = 9
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "passed", found["patch.entries"])
        after["entries"][1]["trapsTaken"] = 2
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")

    def test_an_entry_bound_by_a_module_that_stayed_fails_and_one_by_a_new_module_passes(self) -> None:
        after = self.after_reload_of_a()
        after["entries"].append(entry("0x30", "3"))
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "passed", found["patch.entries"])
        after["entries"].append(entry("0x40", "2"))
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")

    def test_a_coordinated_replacement_keeps_the_runtimes_binding_as_it_was(self) -> None:
        after = self.after_reload_of_a()
        after["entries"][0] = copy.deepcopy(self.before["entries"][0])
        after["modules"][2].update(hadSuccessfulRun=False, runtimePath=self.before["modules"][0]["path"])
        coordinated = [replaced("1", "3", "a", mode="coordinated")]
        found = outcomes(Comparison(self.before, after, coordinated, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "passed", found["patch.entries"])
        self.assertEqual(found["successor:a"]["outcome"], "passed", found["successor:a"])
        # The successor was selected without running, so it does not bind
        # anything, and the runtime keeps its own binding.
        moved = copy.deepcopy(after)
        moved["entries"][0] = entry("0x10", "3")
        found = outcomes(Comparison(self.before, moved, coordinated, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")
        stacked = copy.deepcopy(after)
        stacked["entries"][0] = entry("0x10", "1", "3")
        found = outcomes(Comparison(self.before, stacked, coordinated, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")

    def test_a_reinstall_after_coordinated_replacements_moves_the_runtimes_binding(self) -> None:
        # Audio 6 bound the entry; coordinated replacements installed 10 and
        # then 11, each taking 6's runtime over (runtimePath is 6's file) and
        # keeping binding 1 owned by 6. Replacing 11 by releasing it first
        # releases 6's binding, and 13 binds anew.
        six, ten, eleven = module("6", "audio"), module("10", "audio"), module("11", "audio")
        for successor in (ten, eleven):
            successor.update(runtimePath=six["path"], hadSuccessfulRun=False)
        before = reading([six, ten, eleven], [entry("0x10", "6")])
        before["installed"]["audio"] = "11"
        after = copy.deepcopy(before)
        after["modules"].append(module("13", "audio"))
        after["installed"]["audio"] = "13"
        after["entries"] = [entry("0x10", "13", threadsAtInstall=4)]
        reinstall = [replaced("11", "13", "audio")]
        found = outcomes(Comparison(before, after, reinstall, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "passed", found["patch.entries"])
        self.assertEqual(found["stayed"]["outcome"], "passed", found["stayed"])
        # 6's binding left in place beside 13's is not a reinstall.
        after["entries"] = [entry("0x10", "6", "13")]
        found = outcomes(Comparison(before, after, reinstall, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")
        self.assertEqual(found["patch.entries"]["differences"][0]["binding"], "6")

    def test_a_successor_that_is_not_installed_or_ran_elsewhere_fails(self) -> None:
        after = self.after_reload_of_a()
        after["installed"]["a"] = "1"
        after["modules"][2]["lastExecutor"] = "render"
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["successor:a"]["outcome"], "failed")
        self.assertEqual({d["field"] for d in found["successor:a"]["differences"]}, {"installed generation", "executor"})

    def test_a_split_fails_unless_allowed_and_a_join_left_behind_fails(self) -> None:
        index = [{"object": "counter", "identity": "i1", "joiners": ["/m/a-1.so", "/m/b-2.so"], "unrecorded": False}]
        self.before["index"] = index
        after = self.after_reload_of_a()
        after["index"] = [{"object": "counter", "identity": "i1", "joiners": ["/m/b-2.so"], "unrecorded": False},
                          {"object": "counter", "identity": "i2", "joiners": ["/m/a-3.so"], "unrecorded": False}]
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["shared.index"]["outcome"], "failed")
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], True, None))
        self.assertEqual(found["shared.index"]["outcome"], "passed", found["shared.index"])
        # The old identity's last joiner left and its object stayed.
        after["index"] = [{"object": "counter", "identity": "i1", "joiners": [], "unrecorded": False},
                          {"object": "counter", "identity": "i2", "joiners": ["/m/a-3.so", "/m/b-2.so"],
                           "unrecorded": False}]
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], True, None))
        self.assertEqual(found["shared.index"]["outcome"], "failed")
        self.assertEqual(found["shared.index"]["differences"][0]["identity"], "i1")
        self.assertIn("without a joining module", found["shared.index"]["differences"][0]["problem"])
        after["index"] = [{"object": "counter", "identity": "i1", "joiners": ["/m/a-1.so", "/m/b-2.so", "/m/a-3.so"],
                           "unrecorded": False}]
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["shared.index"]["outcome"], "failed")
        self.assertIn("not the installed one", found["shared.index"]["differences"][0]["problem"])

    def test_after_a_coordinated_replacement_the_successor_holds_its_predecessors_joins(self) -> None:
        index = [{"object": "counter", "identity": "i1", "joiners": ["/m/a-1.so"], "unrecorded": False}]
        self.before["index"] = index
        after = self.after_reload_of_a()
        after["entries"][0] = copy.deepcopy(self.before["entries"][0])
        after["modules"][2].update(runtimePath="/m/a-1.so", hadSuccessfulRun=False)
        after["index"] = copy.deepcopy(index)
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a", mode="coordinated")],
                                    False, None))
        self.assertEqual(found["shared.index"]["outcome"], "passed", found["shared.index"])

    def test_a_module_that_supersedes_several_has_one_successor_check_and_takes_each_ones_bindings(self) -> None:
        # A delivery replaces two earlier ones (39 and 55) by releasing them.
        # The comparison makes one check of the new module, and every binding
        # of both moves to it.
        before = reading([module("39", "d1"), module("55", "d2")], [entry("0x10", "39"), entry("0x20", "55")])
        after = copy.deepcopy(before)
        after["modules"].append(module("60", "d3"))
        after["installed"]["d3"] = "60"
        after["entries"] = [entry("0x10", "60"), entry("0x20", "60")]
        superseding = [{**replaced("39", "60", "d3"), "handedOver": None},
                       {**replaced("55", "60", "d3"), "handedOver": None}]
        checks = list(Comparison(before, after, superseding, False, None).all())
        successors = [outcome for name, outcome in checks if name.startswith("successor:")]
        self.assertEqual(len(successors), 1)
        self.assertEqual((successors[0]["outcome"], successors[0]["replaces"]), ("passed", ["39", "55"]))
        self.assertEqual(dict(checks)["patch.entries"]["outcome"], "passed", dict(checks)["patch.entries"])
        # 55's binding left where it was is a superseding that did not happen.
        after["entries"][1] = entry("0x20", "55")
        found = outcomes(Comparison(before, after, superseding, False, None))
        self.assertEqual(found["patch.entries"]["outcome"], "failed")
        self.assertEqual(found["patch.entries"]["differences"][0]["binding"], "55")

    def test_another_host_process_fails(self) -> None:
        after = self.after_reload_of_a()
        after["hello"]["pid"] = 8
        found = outcomes(Comparison(self.before, after, [replaced("1", "3", "a")], False, None))
        self.assertEqual(found["host"]["differences"][0]["field"], "pid")


class ApplicationFields(unittest.TestCase):
    """A module declares the parts of its state that must survive a change (its
    record's "keep", QTRA_KEEP), and the comparison checks them by each rule.
    """

    KEEP = module_interface.keep_declaration({"objects": ["port", "port/engine"], "requests": [
        {"request": {"status": True},
         "fields": {"lens": "equal", "steps": "rising", "clock": "changes", "avoids.*": "equal"}}]})

    def readings(self, low: dict, high: dict, objects=({}, {})) -> tuple[dict, dict]:
        before = reading([module("1", "a")], [], declared={"a": self.KEEP}, answers={"a": [{"answer": low}]},
                         objects=objects[0])
        after = reading([module("1", "a")], [], declared={"a": self.KEEP}, answers={"a": [{"answer": high}]},
                        objects=objects[1])
        return before, after

    def test_each_rule(self) -> None:
        before, after = self.readings({"lens": True, "steps": 4, "clock": 1, "avoids": {"x": ["text"], "y": [1]}},
                                      {"lens": False, "steps": 3, "clock": 2, "avoids": {"x": ["text"], "z": [2]}})
        found = outcomes(Comparison(before, after, [], False, None))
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
        found = outcomes(Comparison(before, after, [], False, None))
        self.assertEqual(found["a#steps"]["outcome"], "passed")
        before, after = self.readings({"steps": 4}, {})
        found = outcomes(Comparison(before, after, [], False, None))
        self.assertEqual(found["a#steps"]["outcome"], "failed")
        self.assertEqual(found["a#lens"]["outcome"], "passed")
        self.assertEqual(found["a#avoids.*"]["outcome"], "not compared")

    def test_a_field_an_older_generation_did_not_report_is_not_compared(self) -> None:
        before, after = self.readings({"steps": 4}, {"steps": 4, "lens": True})
        found = outcomes(Comparison(before, after, [], False, None))
        self.assertEqual(found["a#lens"]["outcome"], "not compared")
        self.assertEqual(found["a#lens"]["after"], True)

    def test_a_generation_that_declared_nothing_was_sent_nothing_and_is_not_compared(self) -> None:
        # The generation installed before the change predates the declaration,
        # so the reading did not send it a request.
        before, after = self.readings({"lens": 1}, {"lens": 1})
        before["declared"], before["answers"] = {}, {}
        found = outcomes(Comparison(before, after, [], False, None))
        self.assertEqual(found["a#lens"]["outcome"], "not compared")
        self.assertIn("did not declare", found["a#lens"]["note"])

    def test_a_generation_that_was_not_asked_is_not_compared(self) -> None:
        # A coordinated successor has not run. Asking it would give it its
        # first run record, so the reading did not ask it.
        before, after = self.readings({"lens": 1}, {"lens": 1})
        key = ("a", request_key({"status": True}))
        after["answers"][key] = {"module": "1", "notSent": "this generation has not run successfully"}
        found = outcomes(Comparison(before, after, [], False, None))
        self.assertEqual(found["a#lens"]["outcome"], "not compared")
        self.assertIn("was not asked", found["a#lens"]["note"])

    def test_only_a_generation_whose_run_record_a_request_keeps_is_asked(self) -> None:
        from host_state import unrun_reason
        self.assertIsNone(unrun_reason(module("1", "a")))
        self.assertIn("first run record", unrun_reason(module("1", "a", hadSuccessfulRun=False)))
        self.assertIn("under render", unrun_reason(module("1", "a", lastExecutor="render")))

    def test_a_module_not_installed_after_the_change_fails(self) -> None:
        before, after = self.readings({"lens": 1}, {"lens": 1})
        after["installed"]["a"] = None
        after["declared"], after["answers"] = {}, {}
        self.assertEqual(outcomes(Comparison(before, after, [], False, None))["a#lens"]["outcome"], "failed")

    def test_objects_keep_their_id_and_address(self) -> None:
        port = {"id": "5", "address": "0x1", "class": "QObject"}
        before, after = self.readings({}, {}, ({"port": port, "port/engine": {"id": "6", "address": "0x2"}},
                                               {"port": port, "port/engine": {"id": "9", "address": "0x3"}}))
        found = outcomes(Comparison(before, after, [], False, None))
        self.assertEqual(found["object:port"]["outcome"], "passed")
        self.assertEqual(found["object:port/engine"]["outcome"], "failed")
        self.assertEqual(found["object:port/engine"]["differences"],
                         [{"field": "id", "before": "6", "after": "9"},
                          {"field": "address", "before": "0x2", "after": "0x3"}])

    def test_an_expected_change_passes_when_it_happened_and_fails_when_it_did_not(self) -> None:
        port = {"id": "5", "address": "0x1"}
        before, after = self.readings({"lens": 1}, {"lens": 2}, ({"port": port, "port/engine": port},
                                                                 {"port": port, "port/engine": port}))
        watch = Watch(None, expect=["a#lens", "object:port"])
        for name, outcome in Comparison(before, after, [], False, None).all():
            judged = watch.judged(name, outcome)
            if name == "a#lens":
                self.assertEqual(judged["outcome"], "changed as planned")
            elif name == "object:port":
                self.assertEqual(judged["outcome"], "failed")
                self.assertIn("unchanged", judged["note"])


class TimedOut(unittest.TestCase):
    """A request that times out means that the host does not answer within the
    timeout. The readings stop there: the reading before a change stops the
    change before it writes, and the reading after a change reports the
    timeout."""

    class Client:
        def __init__(self) -> None:
            self.asked: list[str] = []

        def request(self, command: str, params: dict | None = None, **_: object) -> object:
            self.asked.append(command)
            if command == "patch.entries":
                raise TimeoutError("timed out waiting for runtime-agent data")
            if command == "module.list":
                return []
            if command == "hello":
                return {"pid": 1}
            raise AssertionError(f"{command} was sent after a request timed out")

        def subscribe(self, prefixes: list) -> None:
            pass

    def test_a_timeout_stops_the_readings_and_the_change(self) -> None:
        client = self.Client()
        watch = Watch(client)
        with self.assertRaises(TimeoutError) as stopped:
            watch.before()
        self.assertIn("the change stopped before its first write", str(stopped.exception))
        self.assertEqual(client.asked, ["module.list", "hello", "module.list", "patch.entries"])


class Declarations(unittest.TestCase):
    def test_a_declaration_that_does_not_follow_the_form_is_refused(self) -> None:
        for keep in ({"objects": "port"}, {"requests": [{"request": {}}]},
                     {"requests": [{"request": {}, "fields": {"x": "same"}}]},
                     {"requests": [{"request": {}, "fields": {"x": "equal"}},
                                   {"request": {"status": True}, "fields": {"x": "equal"}}]},
                     {"requests": [{"module": "a", "request": {}, "fields": {"x": "equal"}}]},
                     {"object": []}):
            with self.subTest(keep=keep), self.assertRaises(ValueError):
                module_interface.keep_declaration(keep)

    def test_an_expected_change_must_name_a_check(self) -> None:
        watch = Watch(None, expect=["patch.entries", "successor:a"])
        watch.prepare([])
        with self.assertRaises(ValueError):
            Watch(None, expect=["object:engine"]).prepare([])

    def test_every_built_module_declares_only_requests_that_change_nothing(self) -> None:
        # A module's run marks it installed and writes its handover
        # (module_handover.h), and the requests sent by a reading must not do
        # either.
        from compile_snippet import preset_tree
        import os
        root = Path(__file__).resolve().parents[1]
        build = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(root)))
        declaring = {}
        for path in sorted(build.glob("agent_snippet_*.so")):
            keep = (module_interface.read(path) or {}).get("keep")
            if keep:
                declaring[path.name] = keep
        if not declaring:
            self.skipTest(f"{build} does not hold a built module that declares the state kept by a change")
        for name, keep in declaring.items():
            for spec in keep["requests"]:
                with self.subTest(module=name, request=spec["request"]):
                    self.assertIn(spec["request"], ({"handover": True}, {"status": True}))


if __name__ == "__main__":
    unittest.main()
