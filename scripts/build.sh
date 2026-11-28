#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
preset=${1:-release}

# The build and the tests run as background work (tools/cpu_weight.py): in a
# scope in background.slice, with a low CPU weight, on the CPUs that are not
# kept for live hosts.
background=(python3 "$root/tools/cpu_weight.py" run --)
"${background[@]}" cmake --preset "$preset" -S "$root"
"${background[@]}" cmake --build --preset "$preset" --parallel

"${background[@]}" ctest --preset "$preset"
