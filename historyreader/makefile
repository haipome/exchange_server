# historyreader. Builds asnw and utils first.
#   make            historyreader (optimized, with debug symbols)
#   make SAN=1      with AddressSanitizer and UBSan
#   make TSAN=1     with ThreadSanitizer

CC      := gcc
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb 2>/dev/null || echo -I/usr/include/mariadb)
CFLAGS  := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -g -MMD -MP $(MYSQL_CFLAGS)
CFLAGS  += -I../asnw/base -I../asnw/http -I../asnw/clients -I../asnw/rpc -I../utils
LDLIBS  := -lmariadb -lev -lpthread -lm

SOURCE  := $(wildcard hr_*.c)
OBJS    := $(SOURCE:.c=.o)
LIBS    := ../utils/libutils.a ../asnw/libas_mysql.a ../asnw/libasnw.a
TARGET  := historyreader

ifeq ($(SAN),1)
# HR_SANITIZER: no crash handler of our own, the sanitizer has its (hr_main.c)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -DHR_SANITIZER
LDFLAGS += -fsanitize=address,undefined
DEPS_FLAGS := CFLAGS="-std=gnu11 -O1 -g -fsanitize=address,undefined"
else ifeq ($(TSAN),1)
CFLAGS  += -O1 -fno-omit-frame-pointer -fsanitize=thread -DHR_SANITIZER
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

../asnw/libas_mysql.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../asnw mysql $(DEPS_FLAGS)

../utils/libutils.a: ../asnw/libasnw.a FORCE
	$(MAKE) -C ../utils $(DEPS_FLAGS)

FORCE:

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f *.o *.d $(TARGET)

-include $(OBJS:.o=.d)
