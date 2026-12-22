#!/bin/bash
set -euo pipefail

expected="$1"; collector="$2"; compiler="$3"; generated="$4"; shift 4
bash "$collector" "$compiler" "$generated" "$@"

# collectcatkeys may emit the same entries in a different order. Keep the header first.
normalize() {
    head -n 1 "$1"
    tail -n +2 "$1" | LC_ALL=C sort
}

normalize "$expected" > "$generated.expected"
normalize "$generated" > "$generated.actual"
diff -u "$generated.expected" "$generated.actual"
