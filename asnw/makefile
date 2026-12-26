# A copy of the asnw repository: README.md, base/, http/, clients/ and rpc/ are
# as they are there, at the commit in VERSION (scripts/sync_asnw.sh). Only this
# makefile is ours, and builds in another way than the README says.
#
# The library, libasnw.a, is base/ and rpc/. What needs one more library is a
# library of its own, so that a program is built without those it does not use:
#   make http     libnwhttp.a, needs nothing more
#   make ws       libnwws.a, needs zlib (zlib1g-dev), links -lnwhttp -lz
#   make httpclt  libnwhttpclt.a, the client, needs libcurl
#                 (libcurl4-openssl-dev), links -lcurl
#   make kafka    libas_kafka.a, needs librdkafka (librdkafka-dev)
#   make mysql    libas_mysql.a, needs MariaDB Connector/C (libmariadb-dev);
#                 a program that includes as_mysql.h needs $(MYSQL_CFLAGS)
#                 too, and links -lmariadb
#   make redis    libas_redis.a, needs hiredis (libhiredis-dev), links -lhiredis
SOURCE  := $(wildcard base/*.c rpc/*.c)
OBJS    := $(SOURCE:.c=.o)
CC      := gcc
CFLAGS  := -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -O2 -g -std=gnu11 -MMD -MP
INCS    := -Ibase -Ihttp -Iclients -Irpc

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
	rm -rf *.d *.o */*.d */*.o $(TARGET) $(HTTP) $(WS) $(HTTPCLT) libas_*.a

$(TARGET) : $(OBJS)
	rm -f $@
	ar -rs $@ $^

$(HTTP) : http/nw_http.o http/nw_http_svr.o
	rm -f $@
	ar -rs $@ $^

$(WS) : http/nw_ws_svr.o
	rm -f $@
	ar -rs $@ $^

$(HTTPCLT) : http/nw_http_clt.o
	rm -f $@
	ar -rs $@ $^

$(KAFKA) : clients/as_kafka.o
	rm -f $@
	ar -rs $@ $^

$(MYSQL) : clients/as_mysql.o
	rm -f $@
	ar -rs $@ $^

$(REDIS) : clients/as_redis.o
	rm -f $@
	ar -rs $@ $^

# INCS, not CFLAGS: the engine passes its CFLAGS on the command line
clients/as_mysql.o : INCS += $(MYSQL_CFLAGS)

.c.o :
	$(CC) $(CFLAGS) -c -o $@ $< $(INCS)

-include $(OBJS:.o=.d) $(wildcard http/*.d clients/*.d)
