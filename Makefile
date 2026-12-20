# pg_1cref/Makefile

MODULE_big = pg_1cref
OBJS = \
	$(WIN32RES) \
	pg_1cref.o \
	recognition.o \
	detour.o \
	estimate.o \
	join.o \
	refcache.o \
	empty.o \
	indexcorr.o \
	parallelio.o
PGFILEDESC = "pg_1cref - FK-like selectivity for 1C reference clauses"

EXTENSION = pg_1cref
DATA = pg_1cref--0.1.sql

# The tests need the library in shared_preload_libraries: run them with
# "make installcheck" against a server started that way.
REGRESS = fields refs passthrough joins indexcorr parallelio

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
