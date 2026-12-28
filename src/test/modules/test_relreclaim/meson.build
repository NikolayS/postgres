# Copyright (c) 2026, PostgreSQL Global Development Group

test_relreclaim_sources = files(
  'test_relreclaim.c',
)

if host_system == 'windows'
  test_relreclaim_sources += rc_lib_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'test_relreclaim',
    '--FILEDESC', 'test_relreclaim - test code for deferred relation reclamation',])
endif

test_relreclaim = shared_module('test_relreclaim',
  test_relreclaim_sources,
  kwargs: pg_test_mod_args,
)
test_install_libs += test_relreclaim

test_install_data += files(
  'test_relreclaim.control',
  'test_relreclaim--1.0.sql',
)

tests += {
  'name': 'test_relreclaim',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'tap': {
    'tests': [
      't/001_enospc.pl',
    ],
  },
}
