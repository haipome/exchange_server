# Tests of utils, under ASan/UBSan (test_rwlock also under TSan).
#   make test      build and run all of them
#   make bench     timings of ut_dec
#   make clean
# Needs ../libutils.a and ../../asnw/libasnw.a built first (make in utils
# and in asnw).
CC     := gcc
CFLAGS := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -g
SAN    := -O1 -fsanitize=address,undefined -fno-sanitize-recover=all
INCS   := -I.. -I. -I../../asnw
LIBS   := ../libutils.a ../../asnw/libasnw.a -lev -lpthread -lz -lm

TESTS  := test_dec_unit test_dec test_dec_plain test_dec_str test_config test_dict test_list \
          test_misc test_pack test_rwlock test_rwlock_tsan test_signal test_skiplist

.PHONY: test bench clean

test: $(TESTS)
	./test_dec_unit
	./test_dec
	./test_dec_plain 1000000
	python3 -I gen_pow10.py > /dev/null
	./test_dec_str
	./test_config
	./test_dict
	./test_list
	./test_misc
	./test_pack
	./test_rwlock 2
	./test_rwlock_tsan 1
	./test_signal 2> /dev/null
	./test_skiplist

test_dec_unit: ../ut_dec.c ../ut_dec.h test_dec_unit.c
	$(CC) $(CFLAGS) $(SAN) -I.. ../ut_dec.c test_dec_unit.c -o $@

test_dec: ../ut_dec.c ../ut_dec.h ref_dec.c ref_dec.h test_dec.c
	$(CC) $(CFLAGS) $(SAN) -I.. -I. ../ut_dec.c ref_dec.c test_dec.c -o $@

test_dec_plain: ../ut_dec.c ../ut_dec.h ref_dec.c ref_dec.h test_dec.c
	$(CC) $(CFLAGS) $(SAN) -DDEC_PLAIN_C -I.. -I. ../ut_dec.c ref_dec.c test_dec.c -o $@

# a long random run against plain arrays: optimized, or it takes minutes
test_skiplist: ../ut_skiplist.c ../ut_skiplist.h test_skiplist.c
	$(CC) $(CFLAGS) $(SAN) -I.. ../ut_skiplist.c test_skiplist.c -o $@

test_list: test_list.c ../libutils.a
	$(CC) $(CFLAGS) -O2 -fsanitize=address,undefined $(INCS) $< $(LIBS) -o $@

test_rwlock: test_rwlock.c ../ut_rwlock.c ../ut_rwlock.h
	$(CC) $(CFLAGS) -O2 -I.. test_rwlock.c ../ut_rwlock.c -lpthread -o $@

test_rwlock_tsan: test_rwlock.c ../ut_rwlock.c ../ut_rwlock.h
	$(CC) $(CFLAGS) -O1 -fsanitize=thread -I.. test_rwlock.c ../ut_rwlock.c -lpthread -o $@

# crashes on purpose, in children: no sanitizer, which would catch them first
test_signal: test_signal.c ../libutils.a ../ut_signal.c ../ut_signal.h
	$(CC) $(CFLAGS) -O1 $(INCS) $< $(LIBS) -o $@

test_%: test_%.c ../libutils.a
	$(CC) $(CFLAGS) $(SAN) $(INCS) $< $(LIBS) -o $@

bench: bench_dec
	./bench_dec

bench_dec: ../ut_dec.c ../ut_dec.h bench_dec.c
	$(CC) $(CFLAGS) -O2 -I.. ../ut_dec.c bench_dec.c -o $@

clean:
	rm -f $(TESTS) bench_dec tsan.txt
