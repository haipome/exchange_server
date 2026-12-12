/*
 * The markets, see me_market.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "me_market.h"
# include "me_match.h"
# include "me_binlog.h"
# include "ut_config.h"
# include "ut_log.h"
# include "ut_misc.h"

static market_t *markets;
static size_t    count;
static dict_t   *by_name;
static dict_t   *by_id;

static uint32_t str_hash(const void *key)
{
    return dict_hash_str(key);
}

static int str_compare(const void *a, const void *b)
{
    return strcmp(a, b);
}

static uint32_t id_hash(const void *key)
{
    return dict_hash_u32((uint32_t)(uintptr_t)key);
}

static int id_compare(const void *a, const void *b)
{
    return (uint32_t)(uintptr_t)a == (uint32_t)(uintptr_t)b ? 0 : 1;
}

/* the fields of a market; -1 with cfg_error at the first that is wrong */
static int read_market(const json_val *node, market_t *m, char **name, char **stock, char **money)
{
    if (read_cfg_uint32(node, "id", &m->id, true, 0) < 0)
        return -1;
    if (read_cfg_str(node, "name", name, true, NULL) < 0)
        return -1;
    if (read_cfg_str(node, "stock", stock, true, NULL) < 0)
        return -1;
    if (read_cfg_str(node, "money", money, true, NULL) < 0)
        return -1;
    if (read_cfg_int(node, "price_prec", &m->price_prec, true, 0) < 0)
        return -1;
    if (read_cfg_int(node, "amount_prec", &m->amount_prec, true, 0) < 0)
        return -1;
    if (read_cfg_dec(node, "min_amount", &m->min_amount, true, NULL) < 0)
        return -1;
    return 0;
}

static int load_one(const json_val *node, market_t *m, size_t i)
{
    char *name = NULL, *stock = NULL, *money = NULL;
    int ret = -1;
    if (!json_is_obj(node)) {
        fprintf(stderr, "markets: item %zu: not an object\n", i);
        return -1;
    }
    if (read_market(node, m, &name, &stock, &money) < 0) {
        fprintf(stderr, "markets: item %zu: %s\n", i, cfg_error());
        goto out;
    }
    size_t len = strlen(name);
    if (len == 0 || len > MARKET_NAME_MAX_LEN) {
        fprintf(stderr, "markets: item %zu: name \"%s\" is empty or longer than %d\n", i, name, MARKET_NAME_MAX_LEN);
        goto out;
    }
    memcpy(m->name, name, len + 1);
    if (m->id == 0) {
        fprintf(stderr, "markets: %s: id must be > 0\n", m->name);
        goto out;
    }
    m->stock = asset_get(stock);
    m->money = asset_get(money);
    if (m->stock == NULL || m->money == NULL || m->stock == m->money) {
        fprintf(stderr, "markets: %s: stock %s and money %s must be two assets of assets.json\n", m->name, stock, money);
        goto out;
    }
    if (m->amount_prec < 0 || m->amount_prec > m->stock->prec) {
        fprintf(stderr, "markets: %s: amount_prec %d is not in [0, %d], the prec of %s\n",
                m->name, m->amount_prec, m->stock->prec, m->stock->name);
        goto out;
    }
    if (m->price_prec < 0 || m->price_prec > DEC_MAX_SCALE) {
        fprintf(stderr, "markets: %s: price_prec %d is not in [0, %d]\n", m->name, m->price_prec, DEC_MAX_SCALE);
        goto out;
    }
    if (dec_sign(m->min_amount) <= 0 || m->min_amount.scale > m->amount_prec ||
            dec_rescale(&m->min_amount, m->min_amount, m->amount_prec, DEC_ROUND_DOWN) < 0) {
        fprintf(stderr, "markets: %s: min_amount must be > 0, with at most %d decimals\n", m->name, m->amount_prec);
        goto out;
    }
    if (dict_find(by_name, m->name) || dict_find(by_id, (void *)(uintptr_t)m->id)) {
        fprintf(stderr, "markets: %s: the name or the id %u is there twice\n", m->name, m->id);
        goto out;
    }

    rwlock_init(&m->lock);
    pthread_spin_init(&m->depth_lock, PTHREAD_PROCESS_PRIVATE);
    /* the microseconds of now: the versions of a book never repeat across
     * restarts, and keep growing as long as it changes less than a
     * million times a second */
    m->book_version = (uint64_t)(current_timestamp() * 1e6);
    m->status = MARKET_STATUS_NORMAL;
    dec_make(&m->last, 0, m->price_prec);
    if (match_init_market(m) < 0) {
        fprintf(stderr, "markets: %s: out of memory for its book\n", m->name);
        goto out;
    }
    if (dict_add(by_name, m->name, m) == NULL) {
        fprintf(stderr, "markets: %s: out of memory\n", m->name);
        goto out;
    }
    if (dict_add(by_id, (void *)(uintptr_t)m->id, m) == NULL) {
        fprintf(stderr, "markets: %s: out of memory\n", m->name);
        goto out;
    }
    ret = 0;

out:
    free(name);
    free(stock);
    free(money);
    return ret;
}

int init_market(const char *path)
{
    json_val *root = cfg_load_file(path);
    if (root == NULL) {
        fprintf(stderr, "markets: %s\n", cfg_error());
        return -1;
    }
    int ret = -1;
    if (!json_is_arr(root) || json_arr_size(root) == 0) {
        fprintf(stderr, "markets: %s: an array of markets is expected\n", path);
        goto out;
    }
    count = json_arr_size(root);
    markets = calloc(count, sizeof(market_t));
    dict_types type = { str_hash, str_compare, NULL, NULL, NULL, NULL };
    by_name = dict_create(&type, (uint32_t)count);
    dict_types type_id = { id_hash, id_compare, NULL, NULL, NULL, NULL };
    by_id = dict_create(&type_id, (uint32_t)count);
    if (markets == NULL || by_name == NULL || by_id == NULL) {
        fprintf(stderr, "markets: out of memory\n");
        goto out;
    }
    for (size_t i = 0; i < count; i++) {
        if (load_one(json_arr_get(root, i), &markets[i], i) < 0)
            goto out;
    }
    ret = 0;

out:
    json_free(root);
    return ret;
}

market_t *market_get(const char *name)
{
    dict_entry *e = dict_find(by_name, name);
    return e ? e->val : NULL;
}

market_t *market_get_id(uint32_t id)
{
    dict_entry *e = dict_find(by_id, (void *)(uintptr_t)id);
    return e ? e->val : NULL;
}

size_t market_count(void)
{
    return count;
}

market_t *market_at(size_t index)
{
    return index < count ? &markets[index] : NULL;
}

void market_set_status(market_t *m, uint32_t status)
{
    if (m->status == status)
        return;
    m->status = status;
    binlog_market(m);
    log_info("market %s %s", m->name, status == MARKET_STATUS_NORMAL ? "resumed" : "suspended");
}

int market_restore(uint32_t id, uint32_t status, dec_t last)
{
    market_t *m = market_get_id(id);
    if (m == NULL) {
        log_error("restore: market id %u is not in markets.json, its state is dropped", id);
        return 0;
    }
    m->status = status;
    m->last = last;
    return 0;
}
