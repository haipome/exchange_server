# me_bench, the load test of matchengine. Builds asnw and utils first.
#   make            me_bench
#   make clean

CC      := gcc
CFLAGS  := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2 -g -I../asnw -I../utils
LIBS    := ../utils/libutils.a ../asnw/libasnw.a
LDLIBS  := -lev -lpthread -lz -lm

.PHONY: all clean

all: me_bench

me_bench: me_bench.c $(LIBS)
	$(CC) $(CFLAGS) -o $@ me_bench.c $(LIBS) $(LDLIBS)

../asnw/libasnw.a:
	$(MAKE) -C ../asnw

../utils/libutils.a: ../asnw/libasnw.a
	$(MAKE) -C ../utils

clean:
	rm -f me_bench
