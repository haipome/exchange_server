/*
 * Signals of the process that every service handles the same way.
 *
 * A crash (SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT) is caught: what the
 * logs hold in their buffers is written out (nw_log_flush_all_signal), a line
 * saying which signal goes to stderr, the stack of the thread that crashed
 * to the log, and the signal is raised again with its default action, so
 * that the process ends as it would have: with a core dump if the system
 * makes one, and the signal as its cause for systemd.
 *
 * The handler runs on the thread that crashed. The threads of asnw leave
 * these signals open for that (nw_loop_block_signals).
 *
 * SIGTERM and the like are not here: they are told on a loop with
 * nw_loop_signal, where anything may be done.
 */

# ifndef _UT_SIGNAL_H_
# define _UT_SIGNAL_H_

# include "nw_log.h"

/*
 * Catch the signals of a crash. log: where the stack goes, NULL for stderr.
 * on_crash: called first in the handler with the signal, NULL for none; it
 * runs in a signal handler, on a thread that may hold any lock, so it may
 * only do what is safe there (write, not printf or malloc). Call it once,
 * at the start, after the logs are made. Returns 0, or -1 if a handler
 * could not be set.
 */
int signal_crash_init(nw_log *log, void (*on_crash)(int signum));

/* SIGPIPE ignored: a write to a peer that is gone fails with EPIPE in place
 * of ending the process */
void signal_ignore_pipe(void);

# endif
