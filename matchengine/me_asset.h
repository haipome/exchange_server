/*
 * The assets, from assets.json: read once at the start, never changed,
 * so read by every thread without a lock.
 */

# ifndef _ME_ASSET_H_
# define _ME_ASSET_H_

# include <stdint.h>
# include <stddef.h>

# include "ut_define.h"
# include "ut_dec.h"

typedef struct asset_t {
    uint32_t id;
    char     name[ASSET_NAME_MAX_LEN + 1];
    int      prec;          /* balances of it have exactly this scale */
} asset_t;

/* read and check assets.json. -1 on failure, with the reason on stderr */
int init_asset(const char *path);

const asset_t *asset_get(const char *name);
const asset_t *asset_get_id(uint32_t id);

size_t asset_count(void);
/* the assets in the order of the file */
const asset_t *asset_at(size_t index);
/* the place of an asset in that order: asset_at(asset_index(a)) == a */
size_t asset_index(const asset_t *asset);

/* a value of the asset as a string with its scale, as "1.50000000" */
const char *asset_str(const asset_t *asset, dec_t val);

# endif
