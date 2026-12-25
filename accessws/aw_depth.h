/*
 * The depth: from the engine, whole and as what has changed.
 */

# ifndef _AW_DEPTH_H_
# define _AW_DEPTH_H_

# include "ut_rpc_pool.h"

/* connect to the port of the engine that says which depth is new, and publish
 * the depth of the topics that are used. engine: the pool for the queries.
 * on_connected
 * is called each time the port is connected: the engine may have other markets
 * then. -1 on failure */
int init_depth(rpc_pool *engine, void (*on_connected)(void));

void fini_depth(void);

# endif
