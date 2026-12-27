/*
 * What ThreadSanitizer is not to report: only the TSan builds (make TSAN=1) of
 * the programs that need it have this file.
 *
 * The buffers of librdkafka are counted with atomic operations and freed by
 * the thread that is done last. The library is not built with TSan, which
 * sees its memcpy and its free but not the count between them, and takes
 * them for a race. The code here is never inside a call of the library when
 * it touches what is its own: no race of ours is lost by it.
 */

const char *__tsan_default_suppressions(void);

const char *__tsan_default_suppressions(void)
{
    return "race:librdkafka.so\n";
}
