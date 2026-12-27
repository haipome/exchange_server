# historywriter. Builds asnw and utils first.
#   make            historywriter (optimized, with debug symbols)
#   make SAN=1      with AddressSanitizer and UBSan
#   make TSAN=1     with ThreadSanitizer

CC      := gcc
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb 2>/dev/null || echo -I/usr/include/mariadb)
CFLAGS  := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -g -MMD -MP $(MYSQL_CFLAGS)
CFLAGS  += -I../asnw/base -I../asnw/http -I../asnw/clients -I../asnw/rpc -I../utils
LDLIBS  := -lrdkafka -lmariadb -lev -lpthread -lm

SOURCE  := $(wildcard hw_*.c)
OBJS    := $(SOURCE:.c=.o)
LIBS    := ../utils/libutils.a ../asnw/libas_kafka.a ../asnw/libas_mysql.a ../asnw/libasnw.a
TARGET  := historywriter

ifeq ($(SAN),1)
# HW_SANITIZER: no crash handler of our own, the sanitizer has its (hw_main.c)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -DHW_SANITIZER
LDFLAGS += -fsanitize=address,undefined
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=address,undefined"
else ifeq ($(TSAN),1)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=thread -DHW_SANITIZER
LDFLAGS += -fsanitize=thread
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=thread"
# the threads of librdkafka made so that TSan sees them, and what it can't see
OBJS    += ut_thread.o ut_suppress.o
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

../asnw/libas_mysql.a: ../asnw/libas_kafka.a FORCE
	$(MAKE) -C ../asnw mysql $(DEPS_FLAGS)

../utils/libutils.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../utils $(DEPS_FLAGS)

FORCE:

ut_thread.o: ../utils/tsan/ut_thread.c
	$(CC) $(CFLAGS) -c -o $@ $<

ut_suppress.o: ../utils/tsan/ut_suppress.c
	$(CC) $(CFLAGS) -c -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f *.o *.d $(TARGET)

-include $(OBJS:.o=.d)
