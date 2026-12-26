# klinereader. Builds asnw and utils first.
#   make            klinereader (optimized, with debug symbols)
#   make SAN=1      with AddressSanitizer and UBSan
#   make TSAN=1     with ThreadSanitizer

CC      := gcc
CFLAGS  := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -g -MMD -MP
CFLAGS  += -I../asnw/base -I../asnw/http -I../asnw/clients -I../asnw/rpc -I../utils
LDLIBS  := -lhiredis -lev -lpthread -lm

SOURCE  := $(wildcard kr_*.c)
OBJS    := $(SOURCE:.c=.o)
LIBS    := ../utils/libutils.a ../asnw/libas_redis.a ../asnw/libasnw.a
TARGET  := klinereader

ifeq ($(SAN),1)
# KR_SANITIZER: no crash handler of our own, the sanitizer has its (kr_main.c)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -DKR_SANITIZER
LDFLAGS += -fsanitize=address,undefined
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=address,undefined"
else ifeq ($(TSAN),1)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=thread -DKR_SANITIZER
LDFLAGS += -fsanitize=thread
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=thread"
else
CFLAGS  += -O2
endif

.PHONY: all clean FORCE

all: $(TARGET)

$(TARGET): $(OBJS) $(LIBS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS) $(LDLIBS)

# the libraries are made by their own makefiles, every time: they know
# when a source of theirs changed, this one does not
../asnw/libasnw.a: FORCE
	$(MAKE) -C ../asnw $(DEPS_FLAGS)

../asnw/libas_redis.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../asnw redis $(DEPS_FLAGS)

../utils/libutils.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../utils $(DEPS_FLAGS)

FORCE:

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f *.o *.d $(TARGET)

-include $(OBJS:.o=.d)
