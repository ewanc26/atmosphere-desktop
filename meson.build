# The C port (docs/c-rewrite-plan.md). It is built and tested next to the Python
# package until the last Python module has been replaced.
project('atmosphere-desktop', 'c',
  version: '0.1.0',
  meson_version: '>= 1.1',
  default_options: ['c_std=c11', 'warning_level=3'])

glib_dep = dependency('glib-2.0', version: '>= 2.74')
gio_dep = dependency('gio-2.0', version: '>= 2.74')
# libwolfram is a hard requirement, so the build refuses to run without it.
wolfram_dep = dependency('wolfram', version: '>= 0.59.0')

version_h = configure_file(
  input: 'src/version.h.in',
  output: 'version.h',
  configuration: configuration_data({'VERSION': meson.project_version()}))

am_core = static_library('am_core', 'src/version.c', version_h,
  include_directories: include_directories('src'),
  dependencies: [glib_dep, gio_dep, wolfram_dep])

test_version = executable('test_version', 'tests/c/test_version.c',
  link_with: am_core,
  dependencies: [glib_dep])
test('C version matches atmosphere_desktop.__version__', test_version,
  args: [meson.project_source_root() / 'atmosphere_desktop' / '__init__.py'])
