# me_bench, the load test of matchengine. Builds asnw and utils first.
#   make            me_bench
#   make clean

CC      := gcc
CFLAGS  := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2 -g
CFLAGS  += -I../asnw/base -I../asnw/http -I../asnw/clients -I../asnw/rpc -I../utils
LIBS    := ../utils/libutils.a ../asnw/libasnw.a
LDLIBS  := -lev -lpthread -lm

.PHONY: all clean FORCE

all: me_bench

me_bench: me_bench.c $(LIBS)
	$(CC) $(CFLAGS) -o $@ me_bench.c $(LIBS) $(LDLIBS)

# the libraries are made by their own makefiles, every time: they know
# when a source of theirs changed, this one does not
../asnw/libasnw.a: FORCE
	$(MAKE) -C ../asnw

../utils/libutils.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../utils

FORCE:

clean:
	rm -f me_bench
