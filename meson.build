project('libfprint-focaltech-c652', ['c', 'cpp'],
  version: '0.1.2',
  license: 'LGPL-2.1-or-later',
  default_options: ['warning_level=2', 'cpp_std=c++17', 'buildtype=release'])

tod    = dependency('libfprint-2-tod-1')
gusb   = dependency('gusb')
opencv = dependency('opencv5', required: false)
if not opencv.found()
  opencv = dependency('opencv4')
endif
fprint = dependency('libfprint-2')
m      = meson.get_compiler('c').find_library('m')

tod_dir = tod.get_variable(pkgconfig: 'tod_driversdir')

ftmatch = static_library('ftmatch', 'src/ftmatch.cpp',
  dependencies: opencv, pic: true)

# The TOD plugin loaded by libfprint/fprintd
shared_module('fprint-2-tod-focaltech-c652', 'src/focaltech_c652.c',
  link_with: ftmatch,
  dependencies: [tod, gusb, opencv, m],
  gnu_symbol_visibility: 'hidden',
  c_args: ['-Wno-unused-parameter'],
  install: true,
  install_dir: tod_dir)

# Development tools (not installed)
executable('ftmatch_eval', 'src/ftmatch_eval.c', link_with: ftmatch, dependencies: [opencv, m])
executable('fptest', 'tools/fptest.c', dependencies: fprint)
accuracy_eval = executable('accuracy_eval', 'tools/accuracy_eval.cpp', include_directories: include_directories('src'),
  link_with: ftmatch, dependencies: [opencv, m])
protocol_test = executable('protocol_test', 'tools/protocol_test.c', link_with: ftmatch,
  dependencies: [tod, fprint, gusb, opencv, m], c_args: ['-Wno-unused-parameter'])
test('capture-protocol', protocol_test)

security_test = executable('security_test', 'tools/security_test.c', link_with: ftmatch,
  dependencies: [tod, fprint, gusb, opencv, m], c_args: ['-Wno-unused-parameter'])
test('security-regressions', security_test, timeout: 10)
private_io_test = executable('private_io_test', 'tools/private_io_test.c', dependencies: fprint)
test('private-exports', private_io_test)
python = find_program('python3')
test('export-integration', python, args: [files('tools/export_test.py'), accuracy_eval], timeout: 40)
libusb = dependency('libusb-1.0')
usb_drain_test = executable('usb_drain_test', 'tools/usb_drain_test.c', dependencies: libusb)
test('diagnostic-usb-drain', usb_drain_test)
accuracy_semantics_test = executable('accuracy_semantics_test', 'tools/accuracy_semantics_test.cpp',
  include_directories: include_directories('src'), dependencies: opencv)
test('accuracy-driver-parity', accuracy_semantics_test)
preparation_test = executable('preparation_test', 'tools/preparation_test.cpp',
  dependencies: opencv)
test('shared-preparation-parity', preparation_test)

# Optional Ubuntu/GNOME configuration: tests use temporary system trees only.
test('gnome-pam-integration', python, args: ['-B', files('tools/pam_integration_test.py')], timeout: 30)
test('gnome-pam-transactions', python, args: ['-B', files('tools/pam_transaction_test.py')], timeout: 30)
test('gnome-pam-generator', python, args: ['-B', files('tools/pam_generator_test.py')], timeout: 90)
test('reader-power-configuration', python, args: ['-B', files('tools/reader_power_test.py')], timeout: 30)
