#!/bin/bash
# collect-catkeys.sh <compiler> <out.catkeys> <source-root> <build-root> <sources...>
#
# Collects the B_TRANSLATE keys of the given sources into a catkeys file.
# collectcatkeys scans *preprocessed* sources: with -DB_COLLECTING_CATKEYS the
# translation macros expand to B_CATKEY(...) markers that its regex finds.
set -euo pipefail
compiler="$1"; out="$2"; srcroot="$3"; buildroot="$4"; shift 4
# Canonical source order (byte-wise), so the output does not depend on how
# the caller lists the files (shell glob collation vs CMake's file(GLOB)).
sources="$(printf '%s\n' "$@" | LC_ALL=C sort)"
pp="$(mktemp "${TMPDIR:-/tmp}/haicode-catkeys-XXXXXX")"
trap 'rm -f "$pp"' EXIT
for f in $sources; do
    "$compiler" -std=c++20 -E -DB_COLLECTING_CATKEYS \
        -I"$srcroot/lib/include" -I"$srcroot/gui/src" -I"$buildroot/gui" \
        "$f" | grep -v '^#' >> "$pp" || true
done
collectcatkeys -s application/x-vnd.haicode -o "$out" "$pp"
