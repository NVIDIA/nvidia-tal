# Vendored libzapp schema-database format files

Copied verbatim from the Zapp monorepo (dcgm/streaming-telemetry/zapp), commit 8118c782
"fix(quic): libzapp: BMC team request - CA trust depends on MsQuic patch" (Hennadiy Brych,
17 Nov 2026; the image pin). First vendored from 700a5b1 "feat(schema): Add schema DB support
for libzapp" (5 Nov 2026); refreshed 18 Nov 2026 after dcgm/streaming-telemetry/zapp!365 renamed the `redfish.*` unit namespace to
`gpumgmt.*` and added the `int64`/`uint64` types:

- `schema_db.fbs` from `api/flatbuffer/schemadb/v1/schema_db.fbs`: the FlatBuffer schema `flatc` compiles the
  JSON database with. libzapp loads the resulting `.bin` (`zapp::SchemaDatabase::Load`).
- `zapp-manifest.schema.json` from `libzapp/schema_db/zapp-manifest.schema.json`: the JSON Schema of the
  authored database; `validate.py` checks the merge output against it when the python `jsonschema` module is available.

One line differs from that commit: `file_identifier` in `schema_db.fbs` is `"NSDB"` (it was `"ZSDB"`). libnst
`rel/0.4.x` e8479dd6 (github.com/NVIDIA/libnst, the revision openbmc pins since 8 Dec 2026) verifies the database
against that identifier and refuses a file compiled with the old one ("not a valid schema database file"). The public
repository ships the generated header only (`api/generated/v1/schema_db_generated.h`), not the `.fbs`, so the line
was changed here and not copied; the generated header shows no other difference from the previous pin.

Refresh both when the libzapp pin moves and the files changed upstream; record the new commit here and
update the two SHA-256 constants in `lib/zapp/test/zapp_wire_schema_test.cpp` (`VendoredSchemaDbFilesMatchPin`
fails until both match and this file names the pin). The
catalogue sources under `catalogue/src` stay the single source of truth; these files only describe the
output format libzapp consumes (decision: converge on the libzapp schema database, 13 Nov 2026).
