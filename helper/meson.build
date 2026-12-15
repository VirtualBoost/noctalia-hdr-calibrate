project(
  'umbriel-hdr-pattern',
  'c',
  version: '0.1.0',
  default_options: ['c_std=c17', 'warning_level=2', 'buildtype=release'],
)

wayland_client = dependency('wayland-client')
wayland_protocols = dependency('wayland-protocols')
wayland_scanner = find_program(
  dependency('wayland-scanner', native: true).get_variable('wayland_scanner'),
)
display_info = dependency('libdisplay-info')
math = meson.get_compiler('c').find_library('m')

protocols_dir = wayland_protocols.get_variable('pkgdatadir')
protocols = {
  'xdg-shell': protocols_dir / 'stable/xdg-shell/xdg-shell.xml',
  'viewporter': protocols_dir / 'stable/viewporter/viewporter.xml',
  'fractional-scale-v1': protocols_dir / 'staging/fractional-scale/fractional-scale-v1.xml',
  'color-management-v1': protocols_dir / 'staging/color-management/color-management-v1.xml',
  'wlr-layer-shell-unstable-v1': files('wlr-layer-shell-unstable-v1.xml'),
}

protocol_sources = []
foreach name, xml : protocols
  protocol_sources += custom_target(
    name + '-client-header',
    input: xml,
    output: name + '-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
  )
  protocol_sources += custom_target(
    name + '-protocol-code',
    input: xml,
    output: name + '-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
  )
endforeach

executable(
  'umbriel-hdr-pattern',
  ['main.c', 'font.c', protocol_sources],
  dependencies: [wayland_client, display_info, math],
  install: true,
)
