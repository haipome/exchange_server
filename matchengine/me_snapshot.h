/*
 * Snapshots of the state, and the restore at the start. See
 * doc/matchengine_design.md, 10.
 */

# ifndef _ME_SNAPSHOT_H_
# define _ME_SNAPSHOT_H_

# include <stdint.h>

/*
 * At the start, before any thread: load the newest good snapshot, then
 * replay the binlog after it. -1 if the state can't be restored.
 */
int restore_state(void);

/* after the threads are there: snapshot_start every snapshot_interval */
int init_snapshot(void);

/*
 * Take a snapshot now, on the main thread: the writers and readers meet at
 * a barrier (each between two requests, holding no lock), the process
 * forks, and the child writes the state while the parent goes on. -1 if one
 * is being written already.
 */
int snapshot_start(void);

/* in a writer or reader thread, at the snapshot task: wait at the barrier.
 * Returns the sequence number of the snapshot: the state at the barrier is
 * that of the records up to it */
uint64_t snapshot_barrier(void);

/* the sequence number of the last snapshot written, 0 if none */
uint64_t snapshot_last(void);

# endif
