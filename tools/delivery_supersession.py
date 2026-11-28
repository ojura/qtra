"""Describe how a delivery could supersede earlier deliveries, without
changing the set of deliveries admitted by the planner."""
from __future__ import annotations

from typing import Any, Iterable


def address(value: str | int | None) -> int | None:
    return int(value, 16) if isinstance(value, str) else value


def propose(earlier: Iterable[Any], candidates: set[tuple[str, int]],
            entries: list[dict[str, Any]], current: Iterable[str] = ()) -> dict[str, Any]:
    """Return a read-only proposal for superseding the `earlier` deliveries.

    Each candidate identifies an entry by its symbol and exact host address,
    and the ordinary delivery planner has not admitted it. Readers of old
    mapped code and objects are reported separately from the entry
    selections. `current` holds the module ids of the earlier deliveries that
    were built from the tree being planned (deliver_units.current_deliveries):
    a dependency on one of them does not need a historical baseline, because
    its code is the tree's code."""
    current = set(current)
    modules = {d.module_id: d for d in earlier}
    selected = {address(row.get("entry")): row for row in entries if row.get("entry")}
    conflicts: list[dict[str, Any]] = []
    proofs: list[dict[str, Any]] = []
    proposed: dict[str, dict[str, Any]] = {}
    selected_candidates = set()

    def issue(into, module, subject, reason, **details):
        into.append({"moduleId": module, "subject": subject, "reason": reason, **details})

    for module, delivery in modules.items():
        history = delivery.history
        verified = bool(history and history.verified and history.mapped)
        item = proposed[module] = {"moduleId": module, "verifiedHistoricalBaseline": verified,
                                   "builtFromThisTree": module in current,
                                   "image": "retain mapped image", "selections": [], "ownedObjects": [],
                                   "dependencies": [], "callers": [],
                                   "wordSelections": [{**word, "proposed": "retain"} for word in delivery.words]}
        if not verified and (history or any((name, data.get("host")) in candidates
                                            for name, data in delivery.members.items())):
            issue(conflicts, module, "historical baseline", "verified historical mapping is missing")
        for name, member in delivery.members.items():
            host = member.get("host")
            site = selected.get(host, {}) if member["role"] == "entry" else {}
            row = {"member": name, "role": member["role"], "host": hex(host) if host else None,
                   "oldReplacement": hex(member["replacement"]), "proposed": "retain"}
            item["selections"].append(row)
            if site:
                row["selectedOwner"] = site.get("selectedOwner")
                row["selectedBinding"] = site.get("selectedBinding")
            if (name, host) not in candidates:
                continue
            if member["role"] != "entry":
                issue(conflicts, module, name, "a host entry candidate does not replace this old selection",
                      role=member["role"], replacement=row["oldReplacement"])
                continue
            if (not verified or str(site.get("selectedBinding")) not in delivery.binding_ids
                    or str(site.get("selectedOwner")) != module
                    or history.members.get(name, {}).get("replacement") != row["oldReplacement"]
                    or address(history.members.get(name, {}).get("host")) != host):
                issue(conflicts, module, name, "the verified historical member is not the observed selected binding")
                continue
            row.update(proposed="replace selection", expectedOwner="proposed delivery",
                       retireOldBindingAfter="new selection and in-flight callers have been accounted for")
            selected_candidates.add((module, name))
            issue(proofs, module, name, "prove entry admission, replacement extraction and in-flight caller drain",
                  bindingId=row["selectedBinding"])
        for name, obj in (history.ownedObjects.items() if history else ()):
            item["ownedObjects"].append({"name": name, **obj, "proposed": "retain",
                                         "expectedOwner": module})

    for module, delivery in modules.items():
        history = delivery.history
        if history is None:
            continue
        item = proposed[module]
        switched = {name for owner, name in selected_candidates if owner == module}
        if switched:
            for obj in item["ownedObjects"]:
                issue(proofs, module, obj["name"], "prove type layout and all readers before changing access to this object",
                      address=obj["address"], liveBytesChanged=obj["changed"])
            for unit, evidence in history.proposed.items():
                if evidence.get("layoutEvidenceMissing"):
                    issue(proofs, module, unit, "proposed layout evidence is missing", detail=evidence["layoutEvidenceMissing"])
                for name, difference in evidence.get("layoutDifferences", {}).items():
                    issue(proofs, module, name, "class layout changed; identify live objects and readers",
                          unit=unit, detail=difference)
        for unit, evidence in history.proposed.items():
            for call in evidence.get("referencesToChangedDefinitions", ()):
                owner = call.get("caller")
                # A caller whose symbol ends in .cold is the cold part split off
                # a function by the compiler, and it belongs to that function.
                root = owner.removesuffix(".cold") if owner else None
                emitted = delivery.definitions.get(owner) if owner else None
                replaced = (root in switched and emitted is not None
                            and address(call.get("callerAddress")) == emitted[0]
                            and (owner != root or emitted[0] == delivery.members[root]["replacement"]))
                item["callers"].append({**call, "unit": unit,
                                       "proposed": "rebuild caller and its reference" if replaced else "retain caller"})
                if not replaced:
                    issue(conflicts, module, call["target"], "retained linked caller still reaches changed old code or data",
                          caller=owner, at=call["at"])
        observed = {d["moduleId"]: d for d in history.dependencies}
        for owner in sorted(observed.keys() | set(history.recordedDependencies or ())):
            dep = observed.get(owner, {"moduleId": owner})
            item["dependencies"].append({**dep, "proposed": "retain referenced image"})
            if not (proposed.get(owner, {}).get("verifiedHistoricalBaseline") or owner in current):
                issue(conflicts, module, owner, "verified historical dependency is missing")
            if dep.get("linkedReferences") and any(candidate_owner == owner for candidate_owner, _ in selected_candidates):
                issue(proofs, module, owner, "direct references survive host entry changes; prove their readers before draining the earlier image",
                      linkedReferences=dep["linkedReferences"])
    return {"mode": "read-only proposal", "admitted": False,
            "modules": list(proposed.values()), "conflicts": conflicts, "missingProofs": proofs}
