#!/usr/bin/env python3
"""Build-time entry point (meson custom_target): merge the catalog sources with the ledger frozen into the libnst
schema database JSON and the NVIDIA catalog JSON, validate, run the spec check, generate the definitions header.

usage: build_catalogue.py <src dir> <out libnst.json> <out nvidia.json> <out definitions.hpp> <out revision file>
                          <out sensor-manifest.static.json> [--baseline-ledger <allocations.json>]

The revision file holds the catalog revision string on one line; it is installed beside the compiled database so the
module can compare the installed database with the revision it was built from (libnst has no Revision() accessor yet).

Nothing here writes into the source tree. A sensor name without an allocated offset fails the build; allocate by
running merge_schema_db.py by hand (without --frozen-ledger) and committing src/allocations.json.
"""
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent


def run(*args: str) -> None:
    r = subprocess.run([sys.executable, *args], capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    sys.stderr.write(r.stderr)
    if r.returncode != 0:
        sys.exit(r.returncode)


def main() -> int:
    src, out_lz, out_nv, out_hpp, out_rev, out_static = sys.argv[1:7]
    extra = sys.argv[7:]  # e.g. --baseline-ledger <file>
    run(str(HERE / "merge_schema_db.py"), src, out_lz, out_nv, "--frozen-ledger")
    run(str(HERE / "validate.py"), out_lz, out_nv)
    run(str(HERE / "spec_check.py"), out_lz, out_nv)
    run(str(HERE / "gen_definitions.py"), out_lz, out_nv, out_hpp, *extra)
    import json
    pathlib.Path(out_rev).write_text(json.load(open(out_lz))["Revision"] + "\n")
    run(str(HERE / "emit_static_manifest.py"), out_lz, out_static)
    # The long description of the catalog rows (non_spec_long_description, where Redfish publishes the value) is
    # documentation for people and not part of the NST specification. It must not reach anything the build installs
    # or compiles in: fail when a generated file carries the field or names a Redfish path.
    leaked = [f for f in (out_lz, out_nv, out_hpp, out_rev, out_static)
              if any(t in pathlib.Path(f).read_text() for t in ("/redfish/", "non_spec_long_description"))]
    if leaked:
        sys.exit("build_catalogue.py: a long description reached a generated file: " + ", ".join(leaked))
    run(str(HERE / "redfish_map.py"), src, "--check", str(HERE.parent / "REDFISH.md"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
