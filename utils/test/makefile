# Tests and benchmark of ut_dec.
#   make test      differential test against ref_dec.c, with ASan/UBSan,
#                  and the same with DEC_PLAIN_C
#   make bench     timings
CC     := gcc
CFLAGS := -std=gnu11 -Wall -Wextra -g
SAN    := -O1 -fsanitize=address,undefined -fno-sanitize-recover=all

.PHONY: test bench clean

test: test_dec test_dec_plain
	./test_dec
	./test_dec_plain 1000000
	python3 -I gen_pow10.py > /dev/null

test_dec: ../ut_dec.c ../ut_dec.h ref_dec.c ref_dec.h test_dec.c
	$(CC) $(CFLAGS) $(SAN) -I.. -I. ../ut_dec.c ref_dec.c test_dec.c -o $@

test_dec_plain: ../ut_dec.c ../ut_dec.h ref_dec.c ref_dec.h test_dec.c
	$(CC) $(CFLAGS) $(SAN) -DDEC_PLAIN_C -I.. -I. ../ut_dec.c ref_dec.c test_dec.c -o $@

bench: bench_dec
	./bench_dec

bench_dec: ../ut_dec.c ../ut_dec.h bench_dec.c
	$(CC) $(CFLAGS) -O2 -I.. ../ut_dec.c bench_dec.c -o $@

clean:
	rm -f test_dec test_dec_plain bench_dec
