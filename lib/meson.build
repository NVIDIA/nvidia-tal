nv_tal_includes = include_directories('include', 'gen', '.', '../common')

subdir('include')

nv_tal_gen = []

# Add source files
sources = ['tal.cpp', 'tal_shmem.cpp', 'tal_smbus.cpp']

shmem = dependency('nvidia-shmem')
nv_tal_deps = [shmem]

if not get_option('smbus-telemetry-target').disabled()
    nv_tal_deps += [smbus_slave_telemetry_dep]
endif

# NST streaming module: identity, knob core and the module itself; the
# catalog is libnst's schema database (lib/gen/nst). libnst supplies
# nst_api.h and the transport; sdbusplus and sdeventplus serve the one
# settings read (no phosphor-dbus-interfaces: the module serves no object,
# the producer publishes the read-out). nst_dep and
# nst_enabled come from the top-level meson.build: the module is built only
# when libnst was found (always for -Dnst=enabled, if present for auto).
if nst_enabled
    nlohmann_json_dep = dependency('nlohmann_json', include_type: 'system')
    openssl_dep = dependency('openssl')
    phosphor_logging_lib_dep = dependency('phosphor-logging')
    # Catalog JSON and definitions header, generated from catalogue/src.
    subdir('gen/nst')
    nv_tal_gen += [nst_definitions_hpp]
    sources += [
        'nst/nst_catalogue.cpp',
        'nst/nst_detail.cpp',
        'nst/nst_identity.cpp',
        'nst/nst_knobs.cpp',
        'nst/nst_settings.cpp',
        'nst/nst_module.cpp',
    ]
    sdbusplus_dep = dependency('sdbusplus')
    sdeventplus_dep = dependency('sdeventplus')
    nv_tal_deps += [
        nst_dep,
        nlohmann_json_dep,
        openssl_dep,
        phosphor_logging_lib_dep,
        sdbusplus_dep,
        sdeventplus_dep,
        dependency('threads'),
    ]
endif
# Create library
libtal = static_library(
    'tal',
    sources,
    # generated headers (nst/definitions.hpp) must exist before any nst/*.cpp compiles
    nv_tal_gen,
    include_directories: nv_tal_includes,
    dependencies: [nv_tal_deps],
    install: true,
)

nv_tal_reqs = []
foreach dep : nv_tal_deps
    if dep.type_name() == 'pkgconfig'
        nv_tal_reqs += dep
    endif
endforeach

import('pkgconfig').generate(
    name: 'nvidia-tal',
    description: 'Nvidia TAL Library',
    version: meson.project_version(),
    requires: nv_tal_reqs,
    libraries: libtal,
)

nv_tal_dep = declare_dependency(
    include_directories: [nv_tal_includes],
    link_with: libtal,
    sources: nv_tal_gen,
    dependencies: nv_tal_deps,
)

if not get_option('libtal-test').disabled()
    subdir('test')
    if nst_enabled
        subdir('nst/test')
    endif
endif

