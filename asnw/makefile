# the library: every nw_*.c. The clients of asnw (as_*.c, from clients/ of
# the asnw repository) are each a library of their own, as each needs one
# more library:
#   make kafka    libas_kafka.a, needs librdkafka (librdkafka-dev)
#   make mysql    libas_mysql.a, needs MariaDB Connector/C (libmariadb-dev);
#                 a program that includes as_mysql.h needs $(MYSQL_CFLAGS)
#                 too, and links -lmariadb
#   make redis    libas_redis.a, needs hiredis (libhiredis-dev), links -lhiredis
SOURCE  := $(filter-out as_%.c, $(wildcard *.c))
OBJS    := $(patsubst %.c, %.o, $(SOURCE))
CC      := gcc
CFLAGS  := -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -O2 -g -std=gnu11 -MMD -MP

# where mysql.h is
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb 2>/dev/null || echo -I/usr/include/mariadb)

.PHONY : all clean kafka mysql redis

TARGET  := libasnw.a
KAFKA   := libas_kafka.a
MYSQL   := libas_mysql.a
REDIS   := libas_redis.a

all : $(TARGET)

kafka : $(KAFKA)

mysql : $(MYSQL)

redis : $(REDIS)

clean :
	rm -rf *.d *.o $(TARGET) libas_*.a

$(TARGET) : $(OBJS)
	rm -f $@
	ar -rs $@ $^

$(KAFKA) : as_kafka.o
	rm -f $@
	ar -rs $@ $^

$(MYSQL) : as_mysql.o
	rm -f $@
	ar -rs $@ $^

$(REDIS) : as_redis.o
	rm -f $@
	ar -rs $@ $^

# INCS, not CFLAGS: the engine passes its CFLAGS on the command line
as_mysql.o : INCS += $(MYSQL_CFLAGS)

.c.o :
	$(CC) $(CFLAGS) -c -o $@ $< $(INCS)

-include $(OBJS:.o=.d) as_kafka.d as_mysql.d as_redis.d
