# NST catalog, generated at build time from the hand-edited sources under
# catalogue/src (same pattern as phosphor-dbus-interfaces: sources in git,
# headers from the build). Outputs land in this build directory, so
# `#include <nst/definitions.hpp>` resolves through the 'gen' include dir.
# Installed: the header the producers compile against and the compiled libnst
# schema database the module loads at init. Nothing generated is committed; the ledger is
# frozen during the build, so an unallocated sensor name fails the build.
python3 = find_program('python3')
catalogue_root = meson.project_source_root() / 'catalogue'
catalogue_src = catalogue_root / 'src'

# Every source file is a dependency, so a source edit regenerates.
catalogue_source_list = run_command(
    python3,
    '-c',
    'import glob,sys; print("\\n".join(sorted(glob.glob(sys.argv[1] + "/**/*.json", recursive=True))))',
    catalogue_src,
    check: true,
).stdout().strip().split('\n')

catalogue_tools = files(
    catalogue_root / 'tools/build_catalogue.py',
    catalogue_root / 'tools/merge_schema_db.py',
    catalogue_root / 'tools/validate.py',
    catalogue_root / 'tools/spec_check.py',
    catalogue_root / 'tools/gen_definitions.py',
    catalogue_root / 'tools/emit_static_manifest.py',
    catalogue_root / 'tools/redfish_map.py',
    catalogue_root / 'REDFISH.md',
    catalogue_root / 'tools/libzapp/zapp-manifest.schema.json',
)

nst_catalogue_gen = custom_target(
    'nst-catalogue',
    output: [
        'nvidia-5703.schemadb.json',
        'catalogue.nvidia.json',
        'definitions.hpp',
        'nvidia-5703.schemadb.revision',
        'sensor-manifest.static.json',
    ],
    command: [
        python3,
        catalogue_root / 'tools/build_catalogue.py',
        catalogue_src,
        '@OUTPUT0@',
        '@OUTPUT1@',
        '@OUTPUT2@',
        '@OUTPUT3@',
        '@OUTPUT4@',
    ],
    # common/dbus_units.json is not a catalog source (it states the unit of a
    # D-Bus property), but the generator reads it for the unit table.
    depend_files: [
        catalogue_tools,
        files(catalogue_source_list),
        files(meson.project_source_root() / 'common/dbus_units.json'),
    ],
    # Installed from here: the header, and the one-line revision file beside
    # the compiled database (the module compares it with its own build;
    # libnst has no Revision() accessor yet). The JSON files stay in the build.
    install: true,
    install_dir: [
        false,
        false,
        get_option('includedir') / 'nst',
        get_option('datadir') / 'nst' / 'schemas',
        get_option('datadir') / 'nst' / 'schemas',
    ],
)
nst_schema_db_json = nst_catalogue_gen[0]
nst_nvidia_json = nst_catalogue_gen[1]
nst_definitions_hpp = nst_catalogue_gen[2]

# The libnst schema database: the same catalog in the format libnst loads
# (schema_db.fbs, vendored under catalogue/tools/libzapp with its provenance),
# compiled by flatc into the .bin the module hands to nst::SchemaDatabase::Load.
# flatc comes from flatbuffers-native in the image build and is resolved
# in the top-level meson.build with libnst; libnst's own schema_db/*.json
# are compiled the same way.
nst_schema_db_fbs = catalogue_root / 'tools/libzapp/schema_db.fbs'
nst_schema_db_bin = custom_target(
    'nst-schema-db-bin',
    input: nst_schema_db_json,
    output: 'nvidia-5703.schemadb.bin',
    command: [
        flatc,
        '--binary',
        '--no-warnings',
        '-o',
        '@OUTDIR@',
        nst_schema_db_fbs,
        '@INPUT@',
    ],
    depend_files: files(nst_schema_db_fbs),
    install: true,
    install_dir: get_option('datadir') / 'nst' / 'schemas',
)

# Review aid, not a gate: `meson test catalogue_new_constants` regenerates the
# catalog against the ledger of the MR's target branch (NST_CATALOGUE_BASE_REF,
# default origin/develop) and prints "new constant: tal::nst::<schema>::<sensor>
# offset N" for every row the change added, then the full generated header, so
# the pipeline's console shows the constants without a local build.
test(
    'catalogue_new_constants',
    find_program('bash'),
    args: [catalogue_root / 'tools/report_new_constants.sh', '--meson-report'],
    workdir: meson.project_source_root(),
    suite: 'catalogue',
    timeout: 120,
)

# The generator and merge tool carry doctests for their string handling
# (C++ literal and comment escaping, the sensor status vocabulary).
foreach tool : ['gen_definitions.py', 'merge_schema_db.py']
    test(
        'catalogue_tool_' + tool.underscorify(),
        python3,
        args: [catalogue_root / 'tools' / tool, '--check'],
        suite: 'catalogue',
    )
endforeach
