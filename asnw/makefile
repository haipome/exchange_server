# the library: every nw_*.c of base/ of the asnw repository. The servers of
# HTTP and WebSocket (nw_http*.c and nw_ws*.c, from its http/) are a library
# each, and so is each of the clients (as_*.c, from its clients/), as they
# need one more library:
#   make http     libnwhttp.a, needs nothing more
#   make ws       libnwws.a, needs zlib (zlib1g-dev), links -lnwhttp -lz
#   make httpclt  libnwhttpclt.a, the client, needs libcurl
#                 (libcurl4-openssl-dev), links -lcurl
#   make kafka    libas_kafka.a, needs librdkafka (librdkafka-dev)
#   make mysql    libas_mysql.a, needs MariaDB Connector/C (libmariadb-dev);
#                 a program that includes as_mysql.h needs $(MYSQL_CFLAGS)
#                 too, and links -lmariadb
#   make redis    libas_redis.a, needs hiredis (libhiredis-dev), links -lhiredis
HTTP_SOURCE := nw_http.c nw_http_svr.c
WS_SOURCE   := $(wildcard nw_ws*.c)
SOURCE  := $(filter-out as_%.c nw_http_clt.c $(HTTP_SOURCE) $(WS_SOURCE), $(wildcard *.c))
OBJS    := $(patsubst %.c, %.o, $(SOURCE))
CC      := gcc
CFLAGS  := -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -O2 -g -std=gnu11 -MMD -MP

# where mysql.h is
MYSQL_CFLAGS := $(shell pkg-config --cflags libmariadb 2>/dev/null || echo -I/usr/include/mariadb)

.PHONY : all clean http ws httpclt kafka mysql redis

TARGET  := libasnw.a
HTTP    := libnwhttp.a
WS      := libnwws.a
HTTPCLT := libnwhttpclt.a
KAFKA   := libas_kafka.a
MYSQL   := libas_mysql.a
REDIS   := libas_redis.a

all : $(TARGET)

http : $(HTTP)

ws : $(WS)

httpclt : $(HTTPCLT)

kafka : $(KAFKA)

mysql : $(MYSQL)

redis : $(REDIS)

clean :
	rm -rf *.d *.o $(TARGET) $(HTTP) $(WS) $(HTTPCLT) libas_*.a

$(TARGET) : $(OBJS)
	rm -f $@
	ar -rs $@ $^

$(HTTP) : $(HTTP_SOURCE:.c=.o)
	rm -f $@
	ar -rs $@ $^

$(WS) : $(WS_SOURCE:.c=.o)
	rm -f $@
	ar -rs $@ $^

$(HTTPCLT) : nw_http_clt.o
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

-include $(OBJS:.o=.d) $(HTTP_SOURCE:.c=.d) $(WS_SOURCE:.c=.d) nw_http_clt.d as_kafka.d as_mysql.d as_redis.d
