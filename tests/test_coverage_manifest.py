"""The analyzer makes a claim only when its evidence establishes the claim.

Each case here produced, or could produce, a report that says a function may be
replaced although the evidence does not show that. A permissive answer from an
admission oracle is worse than not having an oracle, because the answer is
acted on.
"""

import json
import pathlib
import subprocess
import tempfile
import unittest

REPO = pathlib.Path(__file__).resolve().parent.parent
ANALYZER = REPO / "tools" / "analyze_coverage.py"


def build(sources: dict[str, str],
          flags: list[str],
          directory: pathlib.Path,
          target: str = "t",
          per_file_flags: dict[str, list[str]] | None = None) -> pathlib.Path:
    """Compile as CMake does, one object per source under
    CMakeFiles/<target>.dir.

    The layout matters. The analyzer finds a binary's source object by looking
    for that directory in the compile database. A fixture that runs gcc
    straight from a temporary directory does not have a database, so every
    modality comes back unanswered, and a test would pass without exercising
    the case in its name.
    """
    objects = []
    entries = []
    objdir = directory / "CMakeFiles" / f"{target}.dir"
    objdir.mkdir(parents=True, exist_ok=True)
    for name, text in sources.items():
        (directory / name).write_text(text)
        output = f"CMakeFiles/{target}.dir/{name}.o"
        file_flags = flags + (per_file_flags or {}).get(name, [])
        command = ["gcc", "-O2", *file_flags, "-c", name, "-o", output]
        subprocess.run(command, cwd=directory, check=True)
        objects.append(output)
        entries.append({"directory": str(directory), "file": str(directory / name),
                        "output": output, "command": " ".join(command)})

    (directory / "compile_commands.json").write_text(json.dumps(entries, indent=2))
    binary = directory / target
    subprocess.run(["gcc", *objects, "-o", target], cwd=directory, check=True)
    return binary


def analyze(binary: pathlib.Path, build_dir: pathlib.Path, **kwargs) -> dict:
    command = ["python3", str(ANALYZER), "--binary", str(binary),
               "--build-dir", str(build_dir), "--source-hint", "t.c"]
    for key, value in kwargs.items():
        flag = "--" + key.replace("_", "-")
        command += [flag] if value is True else [flag, str(value)]
    result = subprocess.run(command, capture_output=True, text=True, cwd=REPO)
    return json.loads(result.stdout)


PREPARED = ["-fpatchable-function-entry=20,0", "-fno-lto", "-fno-ipa-icf",
            "-fdump-ipa-clones"]


class CoverageAnalyzer(unittest.TestCase):
    def test_missing_target_is_refused(self):
        """A name absent from the binary has neither aliases nor clones, and
        the report must not read that as every question answered."""
        with tempfile.TemporaryDirectory() as raw:
            directory = pathlib.Path(raw)
            binary = build({"t.c": "int f(int x){return x+1;}\nint main(void){return f(1);}"},
                           PREPARED, directory)
            report = analyze(binary, directory, target="nothing_of_this_name")
            self.assertEqual(report["decision"], "refuse")
            self.assertIn("target symbol", report["unknown"])

    def test_unprepared_target_is_refused_on_its_own_ground(self):
        """A reserved area in one function does not count for another. The
        prepared flag is applied to one file only, so the other function really
        is unprepared and has to be refused for that reason and not another."""
        with tempfile.TemporaryDirectory() as raw:
            directory = pathlib.Path(raw)
            binary = build(
                {"prepared.c": "__attribute__((noinline)) int prepared(int x){return x+1;}",
                 "plain.c": "int prepared(int);\nint bare(int x){return x*2;}\n"
                            "int main(void){return prepared(1)+bare(2);}"},
                ["-fno-lto", "-fno-ipa-icf", "-fdump-ipa-clones"], directory,
                per_file_flags={"prepared.c": ["-fpatchable-function-entry=20,0"]})
            report = analyze(binary, directory, target="bare", source_hint="plain.c")
            self.assertEqual(report["decision"], "refuse")
            self.assertIn("prepared entry for this target", report["unknown"])

    def test_prepared_target_in_the_same_binary_is_allowed(self):
        """The counterpart, so the refusal above is about this target and not
        about something wrong with the fixture."""
        with tempfile.TemporaryDirectory() as raw:
            directory = pathlib.Path(raw)
            binary = build(
                {"prepared.c": "__attribute__((noinline)) int prepared(int x){return x+1;}",
                 "plain.c": "int prepared(int);\nint main(void){return prepared(1);}"},
                ["-fno-lto", "-fno-ipa-icf", "-fdump-ipa-clones"], directory,
                per_file_flags={"prepared.c": ["-fpatchable-function-entry=20,0"]})
            report = analyze(binary, directory, target="prepared",
                             source_hint="prepared.c")
            self.assertEqual(report["decision"], "allow", report["unknown"])

    def test_alias_is_refused(self):
        """Two names at one address mean that replacing one replaces both."""
        with tempfile.TemporaryDirectory() as raw:
            directory = pathlib.Path(raw)
            binary = build(
                {"t.c": "__attribute__((noinline)) int alpha(int x){return x*3+1;}\n"
                        "int beta(int x) __attribute__((alias(\"alpha\")));\n"
                        "int main(void){return alpha(1)+beta(2);}"},
                PREPARED, directory)
            report = analyze(binary, directory, target="alpha")
            self.assertIn("beta", report["aliases"])
            self.assertTrue(any(s["what"] == "beta" for s in report["skipped"]))
            self.assertEqual(report["decision"], "refuse")

    def test_dump_belonging_to_another_object_cannot_answer(self):
        """Two targets can compile the same source, each with its own dump. The
        one beside this binary's object is the only one that describes it, and
        renaming it has to change the verdict."""
        with tempfile.TemporaryDirectory() as raw:
            directory = pathlib.Path(raw)
            binary = build({"t.c": "__attribute__((noinline)) int f(int x){return x+1;}\n"
                                   "int main(void){return f(1);}"}, PREPARED, directory)
            before = analyze(binary, directory, target="f")
            self.assertEqual(before["decision"], "allow", before["unknown"])
            self.assertIsNotNone(before["cloneDump"])

            owning = pathlib.Path(before["cloneDump"])
            owning.rename(owning.parent / "belongs_to_something_else.ipa-clones")
            after = analyze(binary, directory, target="f")
            self.assertEqual(after["decision"], "refuse")
            self.assertIn("IPA clone dumps for the owning object", after["unknown"])

    def test_observed_domain_does_not_authorize(self):
        """Seeing one thread does not prove that other threads stay away."""
        with tempfile.TemporaryDirectory() as raw:
            directory = pathlib.Path(raw)
            binary = build({"t.c": "__attribute__((noinline)) int f(int x){return x+1;}\n"
                                   "int main(void){return f(1);}"}, PREPARED, directory)
            observed = analyze(binary, directory, target="f",
                               caller_domain="only the main thread was seen",
                               caller_domain_strength="observed")
            self.assertFalse(observed["callerExecutionDomain"]["authorizesRequestBoundary"])
            declared = analyze(binary, directory, target="f",
                               caller_domain="the main thread only",
                               caller_domain_strength="declared")
            self.assertTrue(declared["callerExecutionDomain"]["authorizesRequestBoundary"])


    def test_local_functions_of_one_name_are_reported_apart(self):
        """Two translation units each define a static function with the same
        name.

        The runtime reaches either function through .symtab and identifies it
        by its value in the file (PatchService::coverageFor), so the manifest
        has to hold one report per function under "<name>@0x<offset>", each
        with its own offset. Neither report may be under the bare name, because
        a report there would answer for both functions.
        """
        with tempfile.TemporaryDirectory() as raw:
            directory = pathlib.Path(raw)
            twin = "__attribute__((noinline)) static int twin(int x){{return x+{n};}}\n"
            binary = build({"a.c": twin.format(n=1) + "int a(int x){return twin(x);}\n",
                            # A constant argument would leave only a constprop
                            # clone of b's twin, so main passes argc.
                            "b.c": twin.format(n=2) + "int a(int);\n"
                                   "int main(int argc, char** argv){(void)argv;return a(argc)+twin(argc);}\n"},
                           PREPARED, directory)
            output = directory / "coverage"
            subprocess.run(["python3", str(ANALYZER), "--binary", str(binary),
                            "--build-dir", str(directory), "--all",
                            "--output-dir", str(output)], check=True, cwd=REPO)
            manifest = json.loads(next(p for p in output.glob("*.json")
                                       if not p.name.endswith(".inline-graph.json"))
                                  .read_text())
            symbols = subprocess.run(["nm", "--defined-only", str(binary)],
                                     capture_output=True, text=True, check=True).stdout
            offsets = sorted(int(line.split()[0], 16) for line in symbols.splitlines()
                             if line.split()[1:] == ["t", "twin"])
            self.assertEqual(len(offsets), 2)
            targets = manifest["targets"]
            self.assertNotIn("twin", targets)
            for offset in offsets:
                report = targets[f"twin@0x{offset:x}"]
                self.assertEqual(report["name"], "twin")
                self.assertEqual(report["offset"], f"0x{offset:x}")
                self.assertTrue(report["local"])


class CoverageFolder(unittest.TestCase):
    """The name of the folder beside an executable that holds its coverage
    manifests is stated once, as RUNTIME_AGENT_COVERAGE_FOLDER in
    CMakeLists.txt. The build writes the manifests into that folder and passes
    its name to coverage_manifest.cpp."""

    def test_the_build_passes_its_folder_to_the_reader(self):
        import sys
        sys.path.insert(0, str(REPO / "tools"))
        from compile_snippet import preset_tree
        tree = preset_tree(REPO)
        cache = (tree / "CMakeCache.txt").read_text().splitlines()
        folder = next(line.split("=", 1)[1] for line in cache
                      if line.startswith("RUNTIME_AGENT_COVERAGE_FOLDER:"))
        entries = [entry for entry in json.loads((tree / "compile_commands.json").read_text())
                   if entry["file"].endswith("src/agent/coverage_manifest.cpp")]
        self.assertTrue(entries)
        for entry in entries:
            command = entry.get("command") or " ".join(entry.get("arguments", []))
            self.assertIn(f'-DRUNTIME_AGENT_COVERAGE_FOLDER=\\"{folder}\\"', command,
                          entry["output"])


if __name__ == "__main__":
    unittest.main()
