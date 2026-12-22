# NST module tests: the module against the libnst schema database this build
# generated (NST_CATALOGUE), identity, the knob core driven from a second
# thread, the settings reply parser, and the module over a fake library and
# a fake settings source. No D-Bus connection, no device, no libnst socket.
nst_test_deps = [
    gtest_dep,
    gmock_dep,
    nst_dep,
    nlohmann_json_dep,
    openssl_dep,
    phosphor_logging_lib_dep,
    sdbusplus_dep,
    sdeventplus_dep,
    shmem,
    dependency('threads'),
]
nst_test_inc = include_directories('..')

nst_tests = {
    'nst_knobs_test': [
        'nst_knobs_test.cpp',
        '../nst_knobs.cpp',
        '../nst_identity.cpp',
    ],
    'nst_settings_test': ['nst_settings_test.cpp', '../nst_settings.cpp'],
    'nst_module_test': [
        'nst_module_test.cpp',
        '../nst_module.cpp',
        '../nst_catalogue.cpp',
        '../nst_detail.cpp',
        '../nst_identity.cpp',
        '../nst_knobs.cpp',
        '../nst_settings.cpp',
    ],
}
foreach name, srcs : nst_tests
    test(
        name,
        executable(
            name,
            srcs + nv_tal_gen,
            implicit_include_directories: false,
            include_directories: [nv_tal_includes, nst_test_inc],
            dependencies: nst_test_deps,
        ),
        workdir: meson.current_source_dir(),
        # The catalog the tests load is the libnst schema database this
        # build generated and compiled.
        env: {'NST_CATALOGUE': nst_schema_db_bin.full_path()},
        depends: [nst_catalogue_gen, nst_schema_db_bin],
        # nst_module_test waits out the module's debounce in many cases
        # and runs for about 25 s; the sanitizer pass of the CI is slower
        # and crossed meson's default of 30 s.
        timeout: name == 'nst_module_test' ? 180 : 30,
    )
endforeach

# Wire-schema guard: the real library over a loopback UDP socket, the bytes
# walked by an independent reader and compared with the layout recorded for
# the libnst pin (WIRE_TYPES.md "Wire-format change detection"). No module
# code: it must compile against the previous pin too, so a wrong library
# fails at run time with the one sentence.
nst_wire_schema_test = executable(
    'nst_wire_schema_test',
    'nst_wire_schema_test.cpp',
    implicit_include_directories: false,
    dependencies: [gtest_dep, nst_dep, openssl_dep, dependency('threads')],
)
test(
    'nst_wire_schema_test',
    nst_wire_schema_test,
    workdir: meson.current_source_dir(),
    env: {
        'NST_CATALOGUE': nst_schema_db_bin.full_path(),
        'NST_INCLUDEDIR': nst_dep.get_variable(
            pkgconfig: 'includedir',
            default_value: '/usr/local/include',
        ),
        'NST_VENDORED_DIR': catalogue_root / 'tools/libzapp',
        'NST_LIBNST_VERSION': nst_dep.version(),
    },
    depends: [nst_schema_db_bin],
)
