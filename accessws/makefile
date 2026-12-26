# accessws. Builds asnw and utils first.
#   make            accessws (optimized, with debug symbols)
#   make SAN=1      with AddressSanitizer and UBSan
#   make TSAN=1     with ThreadSanitizer

CC      := gcc
CFLAGS  := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -g -MMD -MP
CFLAGS  += -I../asnw/base -I../asnw/http -I../asnw/clients -I../asnw/rpc -I../utils
LDLIBS  := -lrdkafka -lcurl -lz -lev -lpthread -lm

SOURCE  := $(wildcard aw_*.c)
OBJS    := $(SOURCE:.c=.o)
LIBS    := ../utils/libutils.a ../asnw/libas_kafka.a ../asnw/libnwws.a ../asnw/libnwhttp.a \
           ../asnw/libnwhttpclt.a ../asnw/libasnw.a
TARGET  := accessws

ifeq ($(SAN),1)
# AW_SANITIZER: no crash handler of our own, the sanitizer has its (aw_main.c)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -DAW_SANITIZER
LDFLAGS += -fsanitize=address,undefined
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=address,undefined"
else ifeq ($(TSAN),1)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=thread -DAW_SANITIZER
LDFLAGS += -fsanitize=thread
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=thread"
# the threads of librdkafka made so that TSan sees them, and what it can't see
OBJS    += me_tsan.o hw_tsan.o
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

../asnw/libas_kafka.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../asnw kafka $(DEPS_FLAGS)

../asnw/libnwhttp.a: ../asnw/libas_kafka.a FORCE
	$(MAKE) -C ../asnw http $(DEPS_FLAGS)

../asnw/libnwws.a: ../asnw/libnwhttp.a FORCE
	$(MAKE) -C ../asnw ws $(DEPS_FLAGS)

../asnw/libnwhttpclt.a: ../asnw/libnwws.a FORCE
	$(MAKE) -C ../asnw httpclt $(DEPS_FLAGS)

../utils/libutils.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../utils $(DEPS_FLAGS)

FORCE:

me_tsan.o: ../matchengine/me_tsan.c
	$(CC) $(CFLAGS) -DME_TSAN_THRD -c -o $@ $<

hw_tsan.o: ../historywriter/hw_tsan.c
	$(CC) $(CFLAGS) -DHW_TSAN -c -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f *.o *.d $(TARGET)

-include $(OBJS:.o=.d)
