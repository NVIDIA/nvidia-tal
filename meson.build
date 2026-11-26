project(
    'TAL',
    'cpp',
    meson_version: '>=1.3.0',
    default_options: [
        'buildtype=debugoptimized',
        'cpp_std=c++23',
        'warning_level=3',
        'werror=true',
    ],
    version: '1.0',
)


if not get_option('smbus-telemetry-target').disabled()
    add_project_arguments('-DENABLE_SMBUS', language: 'cpp')
endif

# NST streaming module (lib/nst): resolved here so the define is set before
# the first target. The module and its tests build when libnst and flatc
# (the catalogue schema database compiler) are both found: always with
# -Dnst=enabled (missing one is an error), when present with the default
# auto, never with disabled. A platform recipe sets the option explicitly;
# a CI image or a developer build turns NST on by having libnst installed.
nst_dep = dependency('libnst', required: get_option('nst'))
flatc = find_program('flatc', required: get_option('nst'))
nst_enabled = nst_dep.found() and flatc.found()
if get_option('nst').auto() and not nst_enabled
    nst_missing = nst_dep.found() ? 'flatc not found' : 'libnst not found'
    message('NST streaming module left out: ' + nst_missing)
endif
if nst_enabled
    add_project_arguments('-DENABLE_NST', language: 'cpp')
    add_project_arguments(
        '-DNST_CATALOGUE_PATH="' + get_option('nst-catalogue') + '"',
        language: 'cpp',
    )
endif

add_project_arguments('-Wno-psabi', language: 'cpp')
add_project_arguments('-Wno-unused-parameter', language: 'cpp')
package_datadir = join_paths(
    get_option('prefix'),
    get_option('datadir'),
    meson.project_name(),
)


if not get_option('smbus-telemetry-target').disabled()
    subdir('smbus-telemetry-target')
    if not get_option('libsmbus-test').disabled()
        subdir('smbus-telemetry-target/test')
    endif
endif

if not get_option('nvidia-tal').disabled()
    subdir('lib')
endif
