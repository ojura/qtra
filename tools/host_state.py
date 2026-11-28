"""Check the state kept by a change to a running host, by reading the host
before the change and after it.

agentctl's reload, up and patch --deliver change a host by loading modules,
handing generations over and binding functions. Each of these commands reads
the host once before its first write and once after its last write (Watch),
and compares the two readings under one set of rules. The core's rules apply
to every application:

  host           the host is the same process: hello's pid, name, build id,
                 ABI and protocol versions, user and socket, and the trap
                 gateways' handler are equal, and the gateways' counts of sites
                 and traps do not fall.
  stayed         every module that was not replaced is identical in every
                 field reported by module.list, and the change reports loading
                 every module that appeared.
  successor:<n>  the module with descriptor name n, loaded by the change as a
                 replacement or as a new module, is the installed generation
                 of its name (agentctl.current_generation). It was admitted by
                 its interface record, or accepted, or admitted the same way as
                 its predecessor, and it ran under the executor declared in its
                 descriptor or, when the descriptor does not declare one, under
                 the executor of its predecessor. A generation selected by
                 snippet.replace (mode "coordinated") did not run. Its executor
                 is the one declared in its descriptor, and the host required
                 that executor to equal the predecessor's.
  patch.entries  every entry listed by patch.entries is unchanged field for
                 field, with two exceptions. trapsTaken counts calls, and it
                 must not fall. The other exception is an entry whose bindings
                 belong to a module replaced by the change after being released
                 first, or to a module loaded and run by the change. In such an
                 entry, each binding of a replaced module must belong to its
                 successor, every other binding must stay, and an added binding
                 must belong to a module loaded and run by the change. A
                 replaced module's bindings include those of the module at its
                 runtimePath in module.list: in an earlier coordinated
                 replacement, the replaced module took over the runtime of that
                 module. A coordinated replacement (snippet.replace) keeps
                 every binding as it was, including the runtime's binding id,
                 owner and selected function. Its successor did not run, so it
                 does not add a binding. Every binding of an entry that appears
                 must belong to a module loaded and run by the change.
  shared.index   the index of shared objects (include/agent/shared_object.h)
                 holds one identity per object name: modules do not join an
                 object at two identities, and module.list does not mark any
                 share as split, unless the change allowed a split
                 (--allow-layout-split). An identity without joiners must be
                 gone from the index once another identity of the same object
                 has joiners. Every join belongs to a loaded module that is the
                 installed generation of its name, unless the join already
                 broke this rule before the change. An object that had joiners
                 before the change still has joiners after it.

Each module declares in its source, beside the code that produces its state,
which parts of that state a change must keep (QTRA_KEEP,
include/agent/module_handover.h):

    QTRA_KEEP(R"({"objects": ["registry", "port/engine"],
                  "requests": [{"request": {"status": true},
                                "fields": {"counts.steps": "rising", "list.*": "equal",
                                           "clock": "changes"}}]})");

The build copies the declaration into the module's interface record ("keep";
module_interface.keep_declaration checks its form), and each reading reads it
from the file of every installed generation. Every change therefore checks the
declarations of the code that runs in the host, without a separate manifest:

  objects   each identified by its object name, or by a path of object names:
            the first is found by name, and each later one is a direct child
            of the one before it. The object must keep its id and its address
            (object.describe). The check is object:<name>. The objects
            declared by every installed generation and by every file loaded
            by the change are read before and after the change.
  requests  a request sent to the module's installed generation, and fields
            of its answer, each a dotted path with a rule
            (module_interface.KEEP_RULES). "*" in a path matches every key of
            an object and every index of a list, and a key is compared where
            both answers have it. The rules are:
              equal    the value after the change equals the value before;
              rising   the number after the change is the same as or larger
                       than the number before, as for a count that is handed
                       over between generations and only grows;
              changes  the value may change; both values are reported.
            Each reading sends each generation the requests declared by that
            generation itself. A field declared by the generation installed
            after the change is checked. The field is not compared when the
            generation installed before the change did not declare the
            request, or answered without the field, as a generation older than
            the declaration does. The check is <descriptor name>#<field>.

The requests must only read. A module's run marks its generation installed
and writes its handover (include/agent/module_handover.h), so every module
read by the checks must answer a request that leaves its state unchanged:
either {"handover": true}, defined by the conventions, or {"status": true},
answered with the module's status in the same way. A generation built before
its module had a declaration is not sent a request. The host records every
run of a module (module.list's lastExecutor, lastAttemptedExecutor,
hadSuccessfulRun, hadAttemptedRun and the target fields) and publishes the
events of its operation. A request leaves that record unchanged only on a
generation whose last run succeeded under its declared executor, so a reading
sends the requests only to such a generation. A generation that has not run,
such as a coordinated replacement's successor, is not asked, and its fields
are not compared. Before the change, the requests are sent first and the host
is read after them; after the change, the host is read first and the requests
are sent after it. The checks' own requests are therefore never between the
two readings.

A change planned to alter a value covered by a check states this with
--expect-change <check>: that check then passes when the value changed, and
fails when the value stayed as it was.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Callable, Iterable, Mapping

GENERIC = {
    "host": "the same host process: hello's pid, name, build id, ABI and protocol versions, user, socket and trap "
            "handler are equal, and its counts of trap sites and traps do not fall",
    "stayed": "every module that was not replaced is identical in every module.list field, and every module that "
              "appeared is one the change loaded",
    "successor:<name>": "each module the change replaced or loaded is the installed generation of its name, was "
                        "admitted, and ran under the executor its descriptor declares",
    "patch.entries": "every entry is unchanged field for field, except trapsTaken, and trapsTaken does not fall; a module "
                     "replaced by releasing it first hands its bindings, and those of the runtime taken over by it, to its "
                     "successor; a coordinated replacement keeps every binding; a binding added belongs to a module "
                     "loaded and run by the change",
    "shared.index": "one identity per shared object (without a split, and with joiners for every identity still in the index), every "
                    "join held by an installed generation, and every object that had joiners still has them",
}

# The fields of hello that identify the host process (HOST_EQUAL), and the
# fields that count (HOST_RISING).
HOST_EQUAL = ("pid", "name", "buildId", "agentAbi", "protocolVersion", "uid", "socket",
              "trapGateways.handlerInstalled", "trapGateways.sigtrapAction")
HOST_RISING = ("trapGateways.sites", "trapGateways.trapsTaken")
# The patch.entries fields that keep counting while the entries are not
# written (patch_service.cpp, trapEntries): the traps taken at a site.
ENTRY_RISING = ("trapsTaken",)
# The fields of an entry rebound by the change that must stay as they were,
# besides the entry's key: a rebind must leave the mapping read-only.
ENTRY_KEPT = ("mappingLeftWritable",)

_ABSENT = object()


def object_check(name: str) -> str:
    return f"object:{name}"


def field_check(module: str, field: str) -> str:
    return f"{module}#{field}"


def successor_check(name: str) -> str:
    return f"successor:{name}"


def path_values(value: Any, path: str) -> dict[str, Any]:
    """Return each concrete path matched by a dotted field path in `value`,
    with the value found there or _ABSENT. "*" matches every key of an object
    and every index of a list."""
    found = {"": value}
    for part in path.split("."):
        nxt: dict[str, Any] = {}
        for where, held in found.items():
            prefix = f"{where}." if where else ""
            if part == "*":
                if isinstance(held, Mapping):
                    nxt.update({f"{prefix}{key}": item for key, item in held.items()})
                elif isinstance(held, list):
                    nxt.update({f"{prefix}{index}": item for index, item in enumerate(held)})
                continue
            if isinstance(held, Mapping):
                nxt[f"{prefix}{part}"] = held.get(part, _ABSENT)
            elif isinstance(held, list) and part.isdigit() and int(part) < len(held):
                nxt[f"{prefix}{part}"] = held[int(part)]
            else:
                nxt[f"{prefix}{part}"] = _ABSENT
        found = nxt
    return found


def shown(value: Any) -> Any:
    return "absent" if value is _ABSENT else value


def number(value: Any) -> float | None:
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, str):
        try:
            return float(value)
        except ValueError:
            return None
    return None


def compare_value(rule: str, before: Any, after: Any) -> tuple[bool, str | None]:
    """Return whether a value kept its rule, and what is wrong when it did
    not."""
    if rule == "changes":
        return True, None
    if rule == "equal":
        return before == after, None
    low, high = number(before), number(after)
    if low is None or high is None:
        return False, "not a number on both sides"
    return high >= low, None if high >= low else "fell"


def entry_key(entry: Mapping[str, Any]) -> tuple:
    """Return the key that identifies an entry of patch.entries from one
    reading to the next: a slot by its caller, symbol, call kind and original
    target, and an entry or a trap site by its kind and address."""
    if entry.get("kind") == "slot":
        return ("slot", entry.get("caller"), entry.get("symbol"), entry.get("callKind"), entry.get("original"))
    return (entry.get("kind") or "entry", entry.get("entry"))


def entry_label(entry: Mapping[str, Any]) -> str:
    kind = entry.get("kind") or "entry"
    where = f" in {entry['caller']}" if entry.get("caller") else ""
    return f"{kind} {entry.get('symbol')}{where} at {entry.get('entry') or entry.get('original')}"


def entry_owners(entry: Mapping[str, Any]) -> list[str]:
    """Return the modules that own the entry's live bindings: the owner of
    every binding of an entry or a trap site, and the owner of a slot's
    selected binding, the only binding listed for a slot."""
    if isinstance(entry.get("bindings"), list):
        return [str(b.get("owner")) for b in entry["bindings"]]
    if entry.get("liveBindings") and str(entry.get("selectedOwner") or "0") != "0":
        return [str(entry["selectedOwner"])]
    return []


def grouped(entries: Iterable[Mapping[str, Any]]) -> dict[tuple, list[Mapping[str, Any]]]:
    found: dict[tuple, list[Mapping[str, Any]]] = {}
    for entry in entries:
        found.setdefault(entry_key(entry), []).append(entry)
    return found


def field_differences(before: Mapping[str, Any], after: Mapping[str, Any], *, rising: Iterable[str] = (),
                      only: Iterable[str] | None = None) -> list[dict]:
    """Return the fields that differ between two objects. A field in `rising`
    is compared as a count that must not fall. With `only`, only those fields
    are compared."""
    rising = set(rising)
    names = list(only) if only is not None else sorted(set(before) | set(after))
    found = []
    for name in names:
        low, high = before.get(name, _ABSENT), after.get(name, _ABSENT)
        rule = "rising" if name in rising else "equal"
        kept, _ = compare_value(rule, low, high)
        if not kept:
            found.append({"field": name, "before": shown(low), "after": shown(high)})
    return found


def changes_from(results: Iterable[Mapping[str, Any]]) -> list[dict]:
    """Return the changes made by a reload or a bring-up, from its per-module
    results: the module loaded for each result ("new"), the generation it
    replaces ("old", or None), whether the old one was handed over or selected
    away ("replaced"), the mode, and whether the new one is installed."""
    found = []
    for result in results:
        loaded = result.get("loaded") or {}
        if "moduleId" not in loaded:
            continue
        old = result.get("supersedes")
        mode = result.get("mode")
        replaced = old is not None and ("handover" in result or (mode == "coordinated" and result.get("installed")))
        found.append({"new": str(loaded["moduleId"]), "old": str(old) if old is not None else None,
                      "name": loaded.get("name"), "replaced": bool(replaced), "mode": mode,
                      "installed": bool(result.get("installed")), "handedOver": result.get("handedOver"),
                      "note": result.get("note")})
    return found


def unrun_reason(module: Mapping[str, Any]) -> str | None:
    """Return why a reading does not send a generation its declared requests,
    or None when it sends them. The host records every run (module.list's
    hadSuccessfulRun, lastExecutor and the rest), so a request leaves that
    record unchanged only on a generation whose last run succeeded under its
    declared executor; the request runs under that executor too. A generation
    that has not run successfully, such as one selected by snippet.replace
    without running it, would get its first run record from the request."""
    if not module.get("hadSuccessfulRun"):
        return ("this generation has not run successfully (a coordinated replacement selects it without running "
                "it), so a request would give it its first run record")
    declared = module.get("declaredExecutor")
    if declared and module.get("lastExecutor") != declared:
        return f"its last run was under {module.get('lastExecutor')}, so a request under {declared} would change its record"
    return None


def request_key(request: Mapping[str, Any]) -> str:
    return json.dumps(request, sort_keys=True, separators=(",", ":"))


class Watch:
    """The two readings of one change, and their comparison. Before anything
    is written, prepare() reads the declarations in the files loaded by the
    change and refuses an --expect-change that does not match any check.
    before() is taken once, by whichever step writes first, and after() reads
    again and compares."""

    def __init__(self, client: Any, *, expect: Iterable[str] = (), allow_split: bool = False,
                 timeout: float = 10.0) -> None:
        self.client = client
        self.expect = set(expect)
        self.allow_split = allow_split
        self.timeout = timeout
        self.first: dict | None = None
        self.incoming: list[dict] = []
        self.records: dict[str, dict | None] = {}
        # Why the host is not read further. A request that timed out shows
        # that the host does not answer within the timeout, and every further
        # request would wait as long.
        self.broken: str | None = None

    @property
    def taken(self) -> bool:
        return self.first is not None

    def declared(self, path: str | Path | None) -> dict | None:
        """Return the keep declaration of the module in the file at `path` (its
        interface record's "keep"), or None. Each file is read once."""
        import module_interface  # noqa: PLC0415
        key = str(path or "")
        if key not in self.records:
            try:
                self.records[key] = (module_interface.read(Path(key)) or {}).get("keep") if key else None
            except (OSError, ValueError, RuntimeError):
                self.records[key] = None
        return self.records[key]

    def installed_declarations(self) -> dict[str, dict]:
        """Return the declaration of each installed generation of the host, by
        descriptor name, or an empty dict without a host."""
        if self.client is None:
            return {}
        reading: dict = {"errors": {}}
        self.installed(reading)
        return reading["declared"]

    def prepare(self, incoming: Iterable[Mapping[str, Any]]) -> None:
        """Take the modules loaded by the change, each {"name": descriptor name
        or None, "file": path}. Before anything is written, refuse an
        --expect-change that does not match any check available to this
        change."""
        self.incoming = [{"name": m.get("name"), "file": str(m["file"])} for m in incoming]
        known = {check["check"] for check in self.plan()["checks"] if "<" not in check["check"]}
        unnamed = {field for m in self.incoming if not m["name"]
                   for spec in (self.declared(m["file"]) or {}).get("requests", []) for field in spec["fields"]}
        for name in self.expect:
            if name in known or (name.startswith("successor:") and len(name) > len("successor:")):
                continue
            module, separator, field = name.partition("#")
            if separator and field in unnamed:
                continue
            raise ValueError(f"--expect-change {name}: there is no such check; the checks are {', '.join(sorted(known))}, "
                             "successor:<descriptor name>, and <descriptor name>#<field> for each field declared by a file of "
                             "this change")

    def plan(self) -> dict:
        """Return the checks of a change and the requests to be sent by its
        readings, from the declarations of the installed generations and of the
        files loaded by the change. A module that is not loaded yet is
        identified by its file."""
        declared = self.installed_declarations()
        for module in self.incoming:
            keep = self.declared(module["file"])
            label = module["name"] or module["file"]
            if keep:
                declared[label] = keep
            elif label in declared:
                del declared[label]
        checks = [{"check": name, "rule": rule} for name, rule in GENERIC.items()]
        objects = sorted({o for keep in declared.values() for o in keep["objects"]})
        checks += [{"check": object_check(name), "rule": "keeps its id and address"} for name in objects]
        requests = []
        import module_interface  # noqa: PLC0415
        for label, keep in sorted(declared.items()):
            for spec in keep["requests"]:
                requests.append({"module": label, "request": spec["request"]})
                checks += [{"check": field_check(label, field), "rule": f"{rule}: {module_interface.KEEP_RULES[rule]}"}
                           for field, rule in spec["fields"].items()]
        for check in checks:
            if check["check"] in self.expect or (check["check"] == "successor:<name>"
                                                 and any(e.startswith("successor:") for e in self.expect)):
                check["expectChange"] = True
        return {"checks": checks, "requests": requests}

    def before(self) -> None:
        """Take the reading before the first write. A request that times out
        stops the change before it writes anything."""
        if self.first is None:
            self.first = self.reading(requests_first=True)
            if self.broken:
                raise TimeoutError(f"the host was read before the change and {self.broken}; the change stopped before its first write")

    def after(self, changes: list[dict], *, unreported: str | None = None) -> dict:
        """Read the host again, compare, and return the checks section: each
        check's outcome, the requests sent by each reading, and, when a check
        failed, the generations replaced by the change, their files and the
        handovers, so the change can be taken back. `unreported` says why the
        change's own report is missing when the change stopped with an
        error."""
        if self.first is None:
            return {"passed": True, "results": [], "note": "the host was not read before a write, so there is no earlier reading to "
                                                           "compare"}
        second = self.reading(requests_first=False)
        results: list[dict] = []
        compare = Comparison(self.first, second, changes, self.allow_split, unreported)
        for name, outcome in compare.all():
            results.append(self.judged(name, outcome))
        matched = {r["check"] for r in results}
        for name in sorted(self.expect - matched):
            results.append({"check": name, "outcome": "failed",
                            "note": "--expect-change listed this check, and the change did not run it"})
        passed = all(r["outcome"] != "failed" for r in results)
        section: dict = {"passed": passed, "results": results,
                         "requests": {"before": self.first["sent"], "after": second["sent"]}}
        notes = [note for note in (unreported, self.broken and f"the reading after the change stopped: {self.broken}")
                 if note]
        if notes:
            section["note"] = "; ".join(notes)
        if not passed:
            section["rollback"] = compare.rollback()
        return section

    def judged(self, name: str, outcome: dict) -> dict:
        """Return a comparison's outcome under --expect-change: an expected
        change passes when the check found a difference, and fails when it did
        not."""
        result = {"check": name, **outcome}
        if name not in self.expect or outcome["outcome"] == "not compared":
            return result
        result["expectChange"] = True
        if outcome["outcome"] == "failed" and outcome.get("differences"):
            result["outcome"] = "changed as planned"
        elif outcome["outcome"] == "passed":
            result["outcome"] = "failed"
            result["note"] = "--expect-change listed this check, and it found the value unchanged"
        return result

    def reading(self, *, requests_first: bool) -> dict:
        reading: dict = {"errors": {}}
        if requests_first:
            self.installed(reading)
            self.answers(reading)
            self.state(reading)
        else:
            self.installed(reading)
            self.state(reading)
            self.answers(reading)
        return reading

    def read(self, reading: dict, name: str, fetch: Callable[[], Any]) -> Any:
        from agentctl import ProtocolError  # noqa: PLC0415
        if self.broken:
            reading["errors"][name] = f"not read: {self.broken}"
            return None
        try:
            reading[name] = fetch()
        except TimeoutError as exc:
            self.broken = f"a request timed out ({exc}), so the host is not read further"
            reading["errors"][name] = str(exc)
        except (ProtocolError, OSError, ValueError) as exc:
            reading["errors"][name] = str(exc)
        return reading.get(name)

    def installed(self, reading: dict) -> dict:
        """Read module.list, the installed generation of every descriptor
        name, and the declaration of each of them."""
        from agentctl import current_generation  # noqa: PLC0415
        self.read(reading, "modules", lambda: self.client.request("module.list"))
        snippets = [m for m in reading.get("modules") or [] if isinstance(m, dict) and m.get("kind") == "snippet"]
        installed: dict[str, str | None] = {}
        declared: dict[str, dict] = {}
        for name in sorted({str(m.get("name")) for m in snippets if m.get("name")}):
            generation = self.read(reading, f"installed {name}",
                                   lambda name=name: current_generation(self.client, name, snippets)[0])
            installed[name] = str(generation["id"]) if generation else None
            keep = self.declared(generation.get("path")) if generation else None
            if keep:
                declared[name] = keep
        reading["installed"], reading["declared"] = installed, declared
        return reading

    def state(self, reading: dict) -> dict:
        """Read hello, patch.entries, the index, and the objects declared by
        the installed generations and by the files loaded by the change.
        module.list is read again here, after the requests of a reading that
        sends them first, so the run records left by those requests are in
        both readings."""
        from agentctl import shared_index  # noqa: PLC0415
        self.read(reading, "hello", lambda: self.client.request("hello", {}))
        self.read(reading, "modules", lambda: self.client.request("module.list"))
        self.read(reading, "entries", lambda: self.client.request("patch.entries"))
        self.read(reading, "index", lambda: shared_index(self.client))
        objects = {o for keep in reading["declared"].values() for o in keep["objects"]}
        objects |= {o for m in self.incoming for o in (self.declared(m["file"]) or {}).get("objects", [])}
        reading["objects"] = {}
        for name in sorted(objects):
            found = self.read(reading, f"object {name}", lambda name=name: self.find_object(name))
            reading["objects"][name] = found if found is not None else {"absent": reading["errors"][f"object {name}"]}
        return reading

    def find_object(self, name: str) -> dict:
        """Return the id, address and class of the object with this name or
        path, or why it was not found."""
        from agentctl import ProtocolError  # noqa: PLC0415
        parts = [part for part in name.split("/") if part]
        try:
            found = self.client.request("object.describe", {"objectName": parts[0]})
            for part in parts[1:]:
                tree = self.client.request("object.tree", {"id": str(found["id"]), "maxDepth": 1})
                child = next((c for c in tree.get("children") or [] if c.get("objectName") == part), None)
                if child is None:
                    return {"absent": f"{found.get('objectName')} does not have a child named {part}"}
                found = child
        except ProtocolError as exc:
            return {"absent": str(exc)}
        return {"id": str(found.get("id")), "address": found.get("address"), "class": found.get("class")}

    def answers(self, reading: dict) -> dict:
        """Send each installed generation the requests declared by it, and
        record each answer, or the reason an answer is missing, by descriptor
        name and request."""
        from agentctl import ProtocolError, run_snippet  # noqa: PLC0415
        reading["answers"], reading["sent"] = {}, []
        if reading["declared"] and not self.broken:
            self.client.subscribe(["operation."])
        records = {str(m.get("id")): m for m in reading.get("modules") or [] if isinstance(m, dict)}
        for name, keep in sorted(reading["declared"].items()):
            module = reading["installed"][name]
            unrun = unrun_reason(records.get(module) or {})
            for spec in keep["requests"]:
                key = (name, request_key(spec["request"]))
                if self.broken:
                    reading["answers"][key] = {"module": module, "error": f"not sent: {self.broken}"}
                    continue
                if unrun:
                    reading["answers"][key] = {"module": module, "notSent": unrun}
                    reading["sent"].append({"module": name, "moduleId": module, "request": spec["request"],
                                            "notSent": unrun})
                    continue
                reading["sent"].append({"module": name, "moduleId": module, "request": spec["request"]})
                try:
                    ran = run_snippet(self.client, module, None, spec["request"], None, self.timeout)
                except TimeoutError as exc:
                    self.broken = f"a request timed out ({exc}), so the host is not read further"
                    reading["answers"][key] = {"module": module, "error": str(exc)}
                    continue
                except ProtocolError as exc:
                    reading["answers"][key] = {"module": module, "error": str(exc)}
                    continue
                data = (ran.get("finished") or {}).get("data") or {}
                reading["answers"][key] = ({"module": module, "answer": data.get("result")}
                                           if data.get("outcome") == "completed" else
                                           {"module": module, "error": data.get("error") or data.get("outcome")})
        return reading


class Comparison:
    """The checks of one change, computed from its two readings and from the
    changes it reports."""

    def __init__(self, before: dict, after: dict, changes: list[dict], allow_split: bool,
                 unreported: str | None) -> None:
        self.before, self.after, self.changes = before, after, changes
        self.allow_split = allow_split
        self.unreported = unreported
        self.replaced = {c["old"] for c in changes if c["replaced"]}
        self.loaded = {c["new"] for c in changes}
        # The modules whose bindings may change: a module replaced after being
        # released first, together with the module at its runtimePath (in an
        # earlier coordinated replacement, the replaced module took over that
        # module's runtime and bindings); and the modules loaded and run by the
        # change. A coordinated successor is selected without running, so it
        # does not bind anything.
        modules = self.modules(before)
        by_path: dict[str, list[str]] = {}
        for module_id, module in modules.items():
            by_path.setdefault(str(module.get("path") or ""), []).append(module_id)
        self.moved: dict[str, str] = {}
        for change in changes:
            if not change["replaced"] or change["mode"] == "coordinated":
                continue
            self.moved[change["old"]] = change["new"]
            runtime = (modules.get(change["old"]) or {}).get("runtimePath")
            for owner in by_path.get(str(runtime), []) if runtime else []:
                self.moved.setdefault(owner, change["new"])
        self.binders = {c["new"] for c in changes if c["mode"] != "coordinated"}

    def all(self) -> Iterable[tuple[str, dict]]:
        yield "host", self.host()
        yield "stayed", self.stayed()
        # One successor check for each module loaded by the change as a
        # replacement or as a new installed module, however many generations
        # it replaced; a delivery that supersedes several earlier deliveries
        # replaces several. patch.entries checks the bindings of each.
        groups: dict[str, list[dict]] = {}
        for change in self.changes:
            if change["replaced"] or (change["old"] is None and change["installed"]):
                groups.setdefault(change["new"], []).append(change)
        for new, group in groups.items():
            yield successor_check(group[0]["name"] or new), self.successor(group)
        yield "patch.entries", self.entries()
        yield "shared.index", self.shared()
        for name in sorted(set(self.before["objects"]) | set(self.after["objects"])):
            yield object_check(name), self.named_object(name)
        declared_before, declared_after = self.before["declared"], self.after["declared"]
        for name in sorted(set(declared_before) | set(declared_after)):
            for spec in (declared_after.get(name) or declared_before[name])["requests"]:
                for field, rule in spec["fields"].items():
                    yield field_check(name, field), self.field(name, spec["request"], field, rule)

    def unread(self, *names: str) -> dict | None:
        for reading, when in ((self.before, "before"), (self.after, "after")):
            for name in names:
                if name in reading["errors"]:
                    return {"outcome": "not compared", "note": f"{name} could not be read {when} the change: "
                                                               f"{reading['errors'][name]}"}
        return None

    @staticmethod
    def outcome(differences: list[dict], **extra: Any) -> dict:
        found = {"outcome": "failed" if differences else "passed", **extra}
        if differences:
            found["differences"] = differences
        return found

    def host(self) -> dict:
        unread = self.unread("hello")
        if unread:
            return unread
        differences = []
        for field in (*HOST_EQUAL, *HOST_RISING):
            rule = "rising" if field in HOST_RISING else "equal"
            low = path_values(self.before["hello"], field)[field]
            high = path_values(self.after["hello"], field)[field]
            if low is _ABSENT and high is _ABSENT:
                continue
            kept, why = compare_value(rule, low, high)
            if not kept:
                differences.append({"field": field, "before": shown(low), "after": shown(high),
                                    **({"why": why} if why else {})})
        return self.outcome(differences, pid=self.after["hello"].get("pid"))

    def modules(self, reading: dict) -> dict[str, dict]:
        return {str(m.get("id")): m for m in reading.get("modules") or [] if isinstance(m, dict)}

    def stayed(self) -> dict:
        unread = self.unread("modules")
        if unread:
            return unread
        before, after = self.modules(self.before), self.modules(self.after)
        replaced = self.replaced
        differences = []
        for module_id, module in before.items():
            if module_id in replaced:
                continue
            if module_id not in after:
                differences.append({"module": module_id, "name": module.get("name"),
                                    "problem": "module.list no longer lists it"})
                continue
            for difference in field_differences(module, after[module_id]):
                differences.append({"module": module_id, "name": module.get("name"), **difference})
        for module_id in sorted(set(after) - set(before), key=lambda i: int(i) if i.isdigit() else 0):
            if module_id not in self.loaded:
                differences.append({"module": module_id, "name": after[module_id].get("name"),
                                    "path": after[module_id].get("path"),
                                    "problem": "it appeared during the change, and the change does not report loading it"
                                               + (f" ({self.unreported})" if self.unreported else "")})
        return self.outcome(differences, compared=len([m for m in before if m not in replaced]))

    def successor(self, group: list[dict]) -> dict:
        """Check the module identified as new by `group`: it must be
        installed, admitted, and run under its executor. `group` holds one
        change for each generation replaced by the module, or the one change
        that loaded it."""
        unread = self.unread("modules")
        if unread:
            return unread
        after = self.modules(self.after)
        before = self.modules(self.before)
        new_id = group[0]["new"]
        new = after.get(new_id)
        olds = [before.get(c["old"]) or {} for c in group if c["old"] and c["replaced"]]
        replaces = [c["old"] for c in group if c["old"] and c["replaced"]]
        modes = sorted({str(c["mode"]) for c in group})
        if new is None:
            return self.outcome([{"problem": f"module {new_id} is not in module.list"}], replaces=replaces)
        name = new.get("name")
        problems = []
        installed = (self.after.get("installed") or {}).get(name)
        if installed != new_id:
            notes = [c["note"] for c in group if c.get("note")]
            problems.append({"field": "installed generation", "expected": new_id, "after": installed,
                             **({"note": "; ".join(notes)} if notes else {})})
        admitted = new.get("admittedBy")
        if admitted not in ("interface", "accepted") and admitted not in {o.get("admittedBy") for o in olds}:
            problems.append({"field": "admittedBy", "before": [o.get("admittedBy") for o in olds], "after": admitted})
        declared = new.get("declaredExecutor")
        if modes == ["coordinated"]:
            for old in olds:
                if declared != old.get("declaredExecutor"):
                    problems.append({"field": "declaredExecutor", "module": str(old.get("id")),
                                     "before": old.get("declaredExecutor"), "after": declared})
            executor = declared
        else:
            from agentctl import recorded_executor  # noqa: PLC0415
            executor = new.get("lastExecutor") if new.get("hadSuccessfulRun") else None
            wanted = declared or next((recorded_executor(o) for o in olds if recorded_executor(o)), None)
            if executor is None or (wanted and executor != wanted):
                problems.append({"field": "executor", "expected": wanted, "after": executor,
                                 "hadSuccessfulRun": new.get("hadSuccessfulRun")})
        return self.outcome(problems, module=new_id, replaces=replaces, mode=modes[0] if len(modes) == 1 else modes,
                            admittedBy=admitted, executor=executor)

    def entries(self) -> dict:
        unread = self.unread("entries")
        if unread:
            return unread
        before, after = grouped(self.before["entries"] or []), grouped(self.after["entries"] or [])
        differences = []
        moved = 0
        for key, olds in before.items():
            news = after.get(key, [])
            for index, old in enumerate(olds):
                new = news[index] if index < len(news) else None
                label = entry_label(old)
                if new is None:
                    differences.append({"entry": label, "problem": "patch.entries no longer lists it",
                                        "before": entry_owners(old)})
                    continue
                owners_before, owners_after = entry_owners(old), entry_owners(new)
                touched = bool(set(owners_before) & set(self.moved)) or bool(set(owners_after) & self.binders)
                if not touched:
                    differences += [{"entry": label, **d} for d in field_differences(old, new, rising=ENTRY_RISING)]
                    continue
                moved += 1
                differences += [{"entry": label, **d} for d in field_differences(old, new, only=ENTRY_KEPT)]
                differences += [{"entry": label, **d} for d in self.owner_differences(owners_before, owners_after)]
        for key, news in after.items():
            for new in news[len(before.get(key, [])):]:
                strangers = [owner for owner in entry_owners(new) if owner not in self.binders]
                if strangers or not entry_owners(new):
                    differences.append({"entry": entry_label(new), "problem": "it appeared during the change, and "
                                        "its bindings do not belong to the modules the change loaded and ran",
                                        "after": entry_owners(new)})
        return self.outcome(differences, entries=sum(len(v) for v in after.values()), changedByTheChange=moved)

    def owner_differences(self, before: list[str], after: list[str]) -> list[dict]:
        """Return how the bindings of an entry rebound by the change differ
        from the expected bindings: the binding of a module replaced after
        being released first, or of the runtime it took over, must belong to
        its successor, every other binding must stay, and an added binding must
        belong to a module loaded and run by the change."""
        remaining = list(after)
        problems = []
        for owner in before:
            allowed = self.moved.get(owner, owner)
            if allowed in remaining:
                remaining.remove(allowed)
            else:
                problems.append({"binding": owner, "expected": allowed, "after": after,
                                 "problem": ("its module was replaced and the successor does not hold a binding here"
                                             if owner in self.moved else "the binding is gone")})
        for owner in remaining:
            if owner not in self.binders:
                problems.append({"binding": owner, "before": before, "after": after,
                                 "problem": "a module the change did not load and run gained a binding here"})
        return problems

    def joins(self, reading: dict) -> tuple[dict[str, dict[str, list[str]]], list[dict]]:
        """Return the index as {object: {identity: [joiner paths]}}, and the
        joins whose path is not the file of an installed generation of a loaded
        module."""
        objects: dict[str, dict[str, list[str]]] = {}
        for entry in reading.get("index") or []:
            objects.setdefault(entry["object"], {})[entry["identity"]] = list(entry["joiners"])
        modules = [m for m in reading.get("modules") or [] if isinstance(m, dict)]
        installed = set(i for i in (reading.get("installed") or {}).values() if i)
        # A join is recorded under the file whose code joined. After a
        # coordinated replacement, that file is the predecessor's file, reported
        # by module.list as the installed generation's runtimePath, so the
        # installed generation holds the join (agentctl.shared_closure reads
        # the index the same way).
        by_path = {module["path"]: module for module in modules if module.get("path")}
        for module in modules:
            if module.get("runtimePath") and str(module.get("id")) in installed:
                by_path[module["runtimePath"]] = module
        faults = []
        for name, identities in objects.items():
            for identity, joiners in identities.items():
                for path in joiners:
                    module = by_path.get(path)
                    if module is None:
                        faults.append({"object": name, "identity": identity, "path": path,
                                       "problem": "the join's file is not a loaded module's"})
                    elif str(module.get("id")) not in installed:
                        faults.append({"object": name, "identity": identity, "path": path,
                                       "module": str(module.get("id")),
                                       "problem": "this generation is not the installed one of its name and still "
                                                  "holds its join"})
        return objects, faults

    def shared(self) -> dict:
        unread = self.unread("index", "modules")
        if unread:
            return unread
        before, faults_before = self.joins(self.before)
        after, faults_after = self.joins(self.after)
        differences = []
        notes = []
        for name, identities in sorted(after.items()):
            if len(identities) < 2:
                continue
            joined = [identity for identity, joiners in identities.items() if joiners]
            if len(joined) > 1:
                split = {"object": name, "identities": identities,
                         "problem": "modules join the object at more than one identity"}
                (notes if self.allow_split else differences).append(split)
            for identity in sorted(set(identities) - set(joined)):
                differences.append({"object": name, "identity": identity, "joinedAt": joined,
                                    "problem": "this identity is still in the index without a joining module: its object "
                                               "was not removed when its last joiner left, and the class's create "
                                               "did not take it over"})
        for module in self.after.get("modules") or []:
            for share in module.get("shares") or [] if isinstance(module, dict) else []:
                if share.get("split") and not self.allow_split:
                    differences.append({"module": str(module.get("id")), "object": share.get("object"),
                                        "identity": share.get("identity"), "problem": "module.list marks it split"})
        known = {(f["object"], f["identity"], f["path"]) for f in faults_before}
        for fault in faults_after:
            if (fault["object"], fault["identity"], fault["path"]) in known:
                notes.append({**fault, "note": "already so before the change"})
            else:
                differences.append(fault)
        for name, identities in sorted(before.items()):
            if not any(identities.values()):
                continue
            if not any((after.get(name) or {}).values()):
                differences.append({"object": name, "before": identities, "after": after.get(name, "absent"),
                                    "problem": "the object had joiners before the change and lost all of them"})
        result = self.outcome(differences, objects={name: sorted(i) for name, i in sorted(after.items())})
        if notes:
            result["notes"] = notes
            if self.allow_split:
                result["allowSplit"] = "--allow-layout-split allowed a split"
        return result

    def named_object(self, name: str) -> dict:
        low = self.before["objects"].get(name) or {}
        high = self.after["objects"].get(name) or {}
        if "absent" in low:
            return {"outcome": "not compared", "note": f"not found before the change: {low['absent']}",
                    "after": high}
        if "absent" in high:
            return self.outcome([{"before": low, "after": "absent", "problem": high["absent"]}])
        differences = field_differences(low, high, only=("id", "address"))
        return self.outcome(differences, **({} if differences else {"id": high.get("id"),
                                                                    "address": high.get("address")}))

    def field(self, name: str, request: Mapping[str, Any], field: str, rule: str) -> dict:
        key = (name, request_key(request))
        if not (self.after.get("installed") or {}).get(name):
            return self.outcome([{"field": field, "problem": f"after the change, {name} does not have an installed generation"}],
                                rule=rule)
        high = self.after["answers"].get(key)
        if high is None:
            return {"outcome": "not compared", "rule": rule,
                    "note": "the generation installed after the change does not declare this request"}
        low = self.before["answers"].get(key)
        if low is None:
            return {"outcome": "not compared", "rule": rule,
                    "note": "the generation installed before the change did not declare this request"}
        for answer, when in ((low, "before"), (high, "after")):
            if "notSent" in answer:
                return {"outcome": "not compared", "rule": rule,
                        "note": f"the generation installed {when} the change was not asked: {answer['notSent']}"}
        if "answer" not in low:
            return {"outcome": "not compared", "rule": rule, "note": f"the request was not answered before the change: {low.get('error')}"}
        if "answer" not in high:
            return self.outcome([{"before": "answered", "after": high.get("error")}], rule=rule)
        lows, highs = path_values(low["answer"], field), path_values(high["answer"], field)
        if "*" in field.split("."):
            common = sorted(set(lows) & set(highs))
            if not common:
                return {"outcome": "not compared", "rule": rule,
                        "note": f"the two answers do not share a key of {field}",
                        "before": sorted(lows), "after": sorted(highs)}
        else:
            common = [field]
            if lows[field] is _ABSENT and highs[field] is not _ABSENT and rule != "changes":
                # The generation before the change is older than the field: the
                # code that reports the field came with the change.
                return {"outcome": "not compared", "rule": rule, "after": shown(highs[field]),
                        "note": f"the answer before the change does not have {field}"}
        differences = []
        for where in common:
            kept, why = compare_value(rule, lows[where], highs[where])
            if not kept or (rule == "changes" and lows[where] != highs[where]):
                entry = {"field": where, "before": shown(lows[where]), "after": shown(highs[where])}
                if why:
                    entry["why"] = why
                differences.append(entry)
        if rule == "changes":
            return {"outcome": "passed", "rule": rule, **({"differences": differences} if differences else {})}
        extra: dict = {"rule": rule}
        if not differences and len(common) == 1:
            value = highs[common[0]]
            if len(json.dumps(shown(value), default=str)) <= 200:
                extra["value"] = shown(value)
        if "*" in field.split("."):
            extra["compared"] = len(common)
            only = sorted((set(lows) | set(highs)) - set(common))
            if only:
                extra["inOneAnswerOnly"] = only
        return self.outcome(differences, **extra)

    def rollback(self) -> list[dict]:
        """Return, for each replacement, the starting points for taking it
        back: the generation it replaced, the file of that generation, and the
        handover read by the new generation when it started. The host keeps the
        file mapped, and a fresh copy of the file runs its code again. The
        stash still holds the handover under the key given here."""
        before = self.modules(self.before)
        found = []
        for change in self.changes:
            if not change["old"]:
                continue
            old = before.get(change["old"]) or {}
            entry = {"outgoing": change["old"], "name": old.get("name") or change["name"], "file": old.get("path"),
                     "incoming": change["new"], "replaced": change["replaced"], "mode": change["mode"]}
            handed = change.get("handedOver")
            if handed:
                entry["handover"] = {"key": handed.get("key"), "writer": handed.get("writer"),
                                     "record": handed.get("record", handed.get("text"))}
            if old.get("path"):
                entry["takeBack"] = (f"agentctl.py reload {old['path']} --replace {change['new']}"
                                     if change["replaced"] else "the outgoing generation is still installed")
            found.append(entry)
        return found
