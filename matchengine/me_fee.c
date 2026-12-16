/*
 * Fee rates by user, see me_fee.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <inttypes.h>
# include <unistd.h>

# include "me_fee.h"
# include "ut_misc.h"
# include "me_config.h"
# include "ut_config.h"
# include "ut_dict.h"
# include "ut_log.h"
# include "nw_timer.h"

/* seconds a table stays after it was replaced: a reader holds it for a
 * lookup, microseconds */
# define FEE_RETIRE_DELAY 10.0

/* the special rates: never changed once published */
typedef struct fee_table {
    dict_t   *dict;         /* user_id -> fee_rate * */
    fee_rate *rates;
    size_t    count;
    struct fee_table *next; /* in the list of the retired ones */
} fee_table;

static fee_table *current;
static fee_table *retired;
static nw_timer   retire_timer;
static bool       retire_timer_set;
static char      *fee_path;

static uint32_t id_hash(const void *key)
{
    return dict_hash_u32((uint32_t)(uintptr_t)key);
}

static int id_compare(const void *a, const void *b)
{
    return a != b;
}

static void table_free(fee_table *t)
{
    if (t == NULL)
        return;
    dict_release(t->dict);
    free(t->rates);
    free(t);
}

static int check_rate(dec_t rate)
{
    dec_t one = DEC_INIT(1, 0);
    return dec_sign(rate) >= 0 && dec_cmp(rate, one) < 0 ? 0 : -1;
}

/* the fields of a special rate; < 0 at the first that is wrong (minus its line), said on stderr */
static int read_rate(const json_val *node, uint32_t *user_id, fee_rate *r)
{
    ERR_RET_LN(read_cfg_uint32(node, "user_id", user_id, true, 0));
    ERR_RET_LN(read_cfg_dec(node, "taker", &r->taker, FEE_PREC, true, NULL));
    ERR_RET_LN(read_cfg_dec(node, "maker", &r->maker, FEE_PREC, true, NULL));
    return 0;
}

/* a new table from the file, or NULL and a message */
static fee_table *table_load(const char *path, char *err, size_t err_size)
{
    fee_table *table = calloc(1, sizeof(fee_table));
    if (table == NULL) {
        snprintf(err, err_size, "out of memory");
        return NULL;
    }
    dict_types type = { id_hash, id_compare, NULL, NULL, NULL, NULL };
    table->dict = dict_create(&type, 64);
    if (table->dict == NULL) {
        snprintf(err, err_size, "out of memory");
        table_free(table);
        return NULL;
    }
    if (access(path, F_OK) != 0)
        return table;   /* no file: nobody has special rates */

    json_val *root = cfg_load_file(path);
    if (root == NULL) {
        snprintf(err, err_size, "%s can't be read: see stderr", path);
        table_free(table);
        return NULL;
    }
    if (!json_is_arr(root)) {
        snprintf(err, err_size, "%s: an array is expected", path);
        goto fail;
    }
    size_t n = json_arr_size(root);
    table->rates = calloc(n ? n : 1, sizeof(fee_rate));
    if (table->rates == NULL) {
        snprintf(err, err_size, "out of memory");
        goto fail;
    }
    for (size_t i = 0; i < n; i++) {
        const json_val *node = json_arr_get(root, i);
        uint32_t user_id;
        fee_rate *rate = &table->rates[i];
        if (!json_is_obj(node)) {
            snprintf(err, err_size, "item %zu: not an object", i);
            goto fail;
        }
        if (read_rate(node, &user_id, rate) < 0) {
            snprintf(err, err_size, "item %zu is wrong: see stderr", i);
            goto fail;
        }
        if (check_rate(rate->taker) < 0) {
            snprintf(err, err_size, "user %u: the taker rate is not in [0, 1)", user_id);
            goto fail;
        }
        if (check_rate(rate->maker) < 0) {
            snprintf(err, err_size, "user %u: the maker rate is not in [0, 1)", user_id);
            goto fail;
        }
        if (dict_find(table->dict, (void *)(uintptr_t)user_id)) {
            snprintf(err, err_size, "user %u is there twice", user_id);
            goto fail;
        }
        if (dict_add(table->dict, (void *)(uintptr_t)user_id, rate) == NULL) {
            snprintf(err, err_size, "out of memory");
            goto fail;
        }
        table->count++;
    }
    json_free(root);
    return table;

fail:
    json_free(root);
    table_free(table);
    return NULL;
}

int init_fee(const char *path)
{
    char err[512];
    fee_path = strdup(path);
    fee_table *t = table_load(path, err, sizeof(err));
    if (t == NULL) {
        fprintf(stderr, "fee: %s\n", err);
        return -1;
    }
    __atomic_store_n(&current, t, __ATOMIC_RELEASE);
    log_info("fee: %zu users with special rates in %s", t->count, path);
    return 0;
}

void fee_get(uint32_t user_id, fee_rate *rate)
{
    fee_table *t = __atomic_load_n(&current, __ATOMIC_ACQUIRE);
    dict_entry *e = t ? dict_find(t->dict, (void *)(uintptr_t)user_id) : NULL;
    if (e) {
        *rate = *(fee_rate *)e->val;
    } else {
        rate->taker = settings.default_taker_fee;
        rate->maker = settings.default_maker_fee;
    }
}

static void on_retire(nw_timer *timer, void *privdata)
{
    while (retired) {
        fee_table *next = retired->next;
        table_free(retired);
        retired = next;
    }
    retire_timer_set = false;
}

int fee_reload(char *err, size_t err_size)
{
    fee_table *t = table_load(fee_path, err, err_size);
    if (t == NULL)
        return -1;
    fee_table *old = __atomic_exchange_n(&current, t, __ATOMIC_ACQ_REL);
    if (old) {
        old->next = retired;
        retired = old;
    }
    /* every reload waits its own delay: a new one starts it again */
    if (retire_timer_set)
        nw_timer_stop(&retire_timer);
    nw_timer_set(&retire_timer, FEE_RETIRE_DELAY, false, on_retire, NULL);
    nw_timer_start(&retire_timer);
    retire_timer_set = true;
    return 0;
}

size_t fee_special_count(void)
{
    fee_table *t = __atomic_load_n(&current, __ATOMIC_ACQUIRE);
    return t ? t->count : 0;
}
