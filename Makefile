EXTENSION = pg_sats
MODULE_big = pg_sats
DATA = pg_sats--0.1.0.sql pg_sats--0.2.0.sql pg_sats--0.1.0--0.2.0.sql
OBJS = src/pg_sats.o

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)

PG_CPPFLAGS = -I$(srcdir)/src
SHLIB_LINK = -lcurl

include $(PGXS)

# Ensure src/ build directory exists
src/pg_sats.o: src/pg_sats.c
	$(CC) $(CFLAGS) $(CPPFLAGS) $(PG_CPPFLAGS) -c -o $@ $<
