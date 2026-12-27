# matchengine. Builds asnw and utils first.
#   make            matchengine (optimized, with debug symbols)
#   make SAN=1      with AddressSanitizer and UBSan
#   make TSAN=1     with ThreadSanitizer

CC      := gcc
CFLAGS  := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -g -MMD -MP
CFLAGS  += -I../asnw/base -I../asnw/http -I../asnw/clients -I../asnw/rpc -I../utils
# librdkafka: the output goes to Kafka (as_kafka of asnw, me_message.c); zlib:
# its crc32, of the binlog and the snapshots
LDLIBS  := -lrdkafka -lz -lev -lpthread -lm

ifeq ($(SAN),1)
# ME_SANITIZER: no crash handler of our own, the sanitizer has its (me_main.c)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -DME_SANITIZER
LDFLAGS += -fsanitize=address,undefined
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=address,undefined"
else ifeq ($(TSAN),1)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=thread -DME_SANITIZER
LDFLAGS += -fsanitize=thread
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=thread"
else
CFLAGS  += -O2
# jemalloc: glibc frees memory made by another thread under the lock of
# its arena, which lengthens the hold of a market lock; that happens with
# balance records of users who trade on several writers (doc 5). The
# sanitizers have their own malloc
LDLIBS  += -ljemalloc
endif

SOURCE  := $(wildcard me_*.c)
OBJS    := $(SOURCE:.c=.o)
ifeq ($(TSAN),1)
# the threads of librdkafka made so that TSan sees them
OBJS    += ut_thread.o
endif
LIBS    := ../utils/libutils.a ../asnw/libas_kafka.a ../asnw/libasnw.a
TARGET  := matchengine

.PHONY: all clean deps FORCE

all: $(TARGET)

$(TARGET): $(OBJS) $(LIBS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS) $(LDLIBS)

# the libraries are made by their own makefiles, every time: they know
# when a source of theirs changed, this one does not
../asnw/libasnw.a: FORCE
	$(MAKE) -C ../asnw $(DEPS_FLAGS)

../asnw/libas_kafka.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../asnw kafka $(DEPS_FLAGS)

../utils/libutils.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../utils $(DEPS_FLAGS)

FORCE:

ut_thread.o: ../utils/tsan/ut_thread.c
	$(CC) $(CFLAGS) -c -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f *.o *.d $(TARGET)

-include $(OBJS:.o=.d)
