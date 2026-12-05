project('evolution-copilot-pane', 'c',
  version: '0.2.1',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
  ],
)

evo_shell_dep  = dependency('evolution-shell-3.0')
evo_mail_dep   = dependency('evolution-mail-3.0')
webkit_dep     = dependency('webkit2gtk-4.1')
camel_dep      = dependency('camel-1.2')
eds_dep        = dependency('libedataserver-1.2')
soup_dep       = dependency('libsoup-3.0')
json_dep       = dependency('json-glib-1.0')
xml_dep        = dependency('libxml-2.0')
gtk_dep        = dependency('gtk+-3.0')

evo_moduledir = evo_shell_dep.get_variable(pkgconfig: 'moduledir', default_value: '/usr/lib/evolution/modules')
pkgdatadir = join_paths(get_option('prefix'), get_option('datadir'), 'evolution-copilot-pane')

conf = configuration_data()
conf.set_quoted('COPILOT_PANE_DATADIR', pkgdatadir)
conf.set_quoted('COPILOT_PANE_VERSION', meson.project_version())
configure_file(output: 'config.h', configuration: conf)

sources = files(
  'src/module-copilot-pane.c',
  'src/e-copilot-shell-view-ext.c',
  'src/e-copilot-pane.c',
  'src/e-copilot-resolver.c',
)

shared_module('module-copilot-pane',
  sources,
  name_prefix: '',
  dependencies: [
    evo_shell_dep,
    evo_mail_dep,
    webkit_dep,
    camel_dep,
    eds_dep,
    soup_dep,
    json_dep,
    xml_dep,
    gtk_dep,
  ],
  c_args: [
    '-Wno-unused-parameter',
    '-Wno-deprecated-declarations',
  ],
  install: true,
  install_dir: evo_moduledir,
)

install_data(
  'data/inject.js',
  'data/inject.css',
  install_dir: pkgdatadir,
)

install_data(
  'data/evolution-copilot.svg',
  install_dir: join_paths(pkgdatadir, 'icons', 'hicolor', 'scalable', 'actions'),
)

install_data(
  'data/evolution-copilot.svg',
  install_dir: join_paths(pkgdatadir, 'icons'),
)

install_data(
  'data/evolution-copilot.svg',
  install_dir: join_paths(get_option('prefix'), get_option('datadir'), 'icons', 'hicolor', 'scalable', 'actions'),
)
