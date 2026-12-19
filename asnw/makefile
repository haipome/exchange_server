# the library: every nw_*.c. The clients of asnw (as_*.c, from clients/ of
# the asnw repository) are each a library of their own, as each needs one
# more library: make kafka builds libas_kafka.a, which needs librdkafka
SOURCE  := $(filter-out as_%.c, $(wildcard *.c))
OBJS    := $(patsubst %.c, %.o, $(SOURCE))
CC      := gcc
CFLAGS  := -Wall -Wextra -Wno-unused-parameter -Wno-pointer-arith -Wno-strict-aliasing -O2 -g -std=gnu11 -MMD -MP

.PHONY : all clean kafka

TARGET  := libasnw.a
KAFKA   := libas_kafka.a

all : $(TARGET)

kafka : $(KAFKA)

clean :
	rm -rf *.d *.o $(TARGET) libas_*.a

$(TARGET) : $(OBJS)
	rm -f $@
	ar -rs $@ $^

$(KAFKA) : as_kafka.o
	rm -f $@
	ar -rs $@ $^

.c.o :
	$(CC) $(CFLAGS) -c -o $@ $< $(INCS)

-include $(OBJS:.o=.d) as_kafka.d
