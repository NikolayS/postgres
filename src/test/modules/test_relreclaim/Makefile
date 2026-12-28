# src/test/modules/test_relreclaim/Makefile

PGFILEDESC = "test_relreclaim - test code for deferred relation reclamation"

MODULE_big = test_relreclaim
OBJS = \
	$(WIN32RES) \
	test_relreclaim.o

EXTENSION = test_relreclaim
DATA = test_relreclaim--1.0.sql

TAP_TESTS = 1

ifdef USE_PGXS
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = src/test/modules/test_relreclaim
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif
