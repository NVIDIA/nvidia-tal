#!/bin/bash
# Review aid for catalog changes: regenerate the catalog outputs and name
# every constant the change adds compared with the ledger of a base ref.
#
#   catalogue/tools/report_new_constants.sh <base ref> <out dir>
#   catalogue/tools/report_new_constants.sh --meson-report      (from `meson test`)
#
# Prints "new constant: tal::nst::<schema>::<sensor> offset N" per added row
# (nothing when the ledger is unchanged). In --meson-report mode the base ref is
# $NST_CATALOGUE_BASE_REF (default origin/develop), the outputs go to a
# temporary directory and the full generated header is printed afterwards, so
# the MR pipeline console carries the constants. Never fails on content.
set -uo pipefail
cd "$(dirname "$0")/../.."
if [ "${1:-}" = "--meson-report" ]; then
    base=${NST_CATALOGUE_BASE_REF:-origin/develop}
    out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
    report=1
else
    base=${1:?base ref}; out=${2:?out dir}; mkdir -p "$out"; report=0
fi
if git show "$base:catalogue/src/allocations.json" > "$out/baseline.allocations.json" 2>/dev/null; then
    echo "baseline ledger: $base"
else
    echo "note: $base has no catalogue ledger (or is not a ref here); every constant is reported as new"
    echo '{}' > "$out/baseline.allocations.json"
fi
python3 catalogue/tools/build_catalogue.py catalogue/src \
    "$out/nvidia-5703.schemadb.json" "$out/catalogue.nvidia.json" "$out/definitions.hpp" "$out/nvidia-5703.schemadb.revision" "$out/sensor-manifest.static.json" \
    --baseline-ledger "$out/baseline.allocations.json" || exit $?
n=$(grep -c "^new constant:" <(python3 catalogue/tools/gen_definitions.py "$out/nvidia-5703.schemadb.json" "$out/catalogue.nvidia.json" "$out/definitions.hpp" --baseline-ledger "$out/baseline.allocations.json"))
echo "new constants relative to $base: $n"
if [ "$report" = 1 ]; then
    echo "---- generated nst/definitions.hpp ----"; cat "$out/definitions.hpp"; echo "---- end ----"
fi
exit 0
