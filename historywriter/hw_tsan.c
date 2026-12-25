/*
 * What ThreadSanitizer is not to report: a TSan build only (make TSAN=1
 * defines HW_TSAN); other builds compile nothing here.
 *
 * The buffers of librdkafka are counted with atomic operations and freed by
 * the thread that is done last. The library is not built with TSan, which
 * sees its memcpy and its free but not the count between them, and takes
 * them for a race. The code here is never inside a call of the library when
 * it touches what is its own: no race of ours is lost by it.
 */

# ifdef HW_TSAN

const char *__tsan_default_suppressions(void);

const char *__tsan_default_suppressions(void)
{
    return "race:librdkafka.so\n";
}

# else

/* a file with nothing in it is no C */
typedef int hw_tsan_unused;

# endif
