SOURCE  := $(wildcard *.c)
OBJS    := $(patsubst %.c, %.o, $(SOURCE))
CC      := gcc
CFLAGS  := -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -O2 -g -std=gnu11 -MMD -MP
INCS    := -I../asnw/base -I../asnw/http -I../asnw/clients -I../asnw/rpc
# where mysql.h is, if it is: ut_config.c has the loaders of MySQL and Redis
# only where their headers are installed. Clean after installing them
INCS    += $(shell pkg-config --cflags libmariadb 2>/dev/null || echo -I/usr/include/mariadb)

.PHONY : all clean

TARGET  := libutils.a

all : $(TARGET)

clean :
	rm -rf *.d *.o $(TARGET)

$(TARGET) : $(OBJS)
	rm -f $@
	ar -rs $@ $^
.c.o :
	$(CC) $(CFLAGS) -c -o $@ $< $(INCS)

-include $(OBJS:.o=.d)
