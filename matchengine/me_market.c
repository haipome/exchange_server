/*
 * The markets, see me_market.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "me_market.h"
# include "me_order.h"
# include "me_binlog.h"
# include "me_config.h"
# include "ut_config.h"
# include "nw_log.h"
# include "ut_misc.h"
# include "nw_loop.h"

static market_t *markets;
static size_t    count;
static int       group_count;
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

/* the fields of a market; < 0 at the first that is wrong (minus its line), said on stderr */
static int read_market(const json_val *node, market_t *market, char **name, char **stock, char **money,
        char **group)
{
    ERR_RET_LN(read_cfg_uint32(node, "id", &market->id, true, 0));
    ERR_RET_LN(read_cfg_str(node, "name", name, true, NULL));
    ERR_RET_LN(read_cfg_str(node, "stock", stock, true, NULL));
    ERR_RET_LN(read_cfg_str(node, "money", money, true, NULL));
    ERR_RET_LN(read_cfg_int(node, "price_prec", &market->price_prec, true, 0));
    ERR_RET_LN(read_cfg_int(node, "amount_prec", &market->amount_prec, true, 0));
    ERR_RET_LN(read_cfg_dec(node, "min_amount", &market->min_amount, market->amount_prec, true, NULL));
    ERR_RET_LN(read_cfg_str(node, "writer", group, false, NULL));
    char def[64];
    snprintf(def, sizeof(def), "%s", dec_str(settings.market_order_protect, false));
    ERR_RET_LN(read_cfg_dec(node, "market_order_protect", &market->protect, PROTECT_PREC, false, def));
    return 0;
}

/* depth_steps: optional, an array of strings, from small to big. The engine
 * only gives them out (market.list), for those who offer the depth to
 * clients: depth.query takes any step. Which are of use depends on the price
 * of the market, which is not known here: so there is no default but none */
static int load_depth_steps(const json_val *node, market_t *market)
{
    const json_val *steps = json_obj_get(node, "depth_steps");
    if (steps == NULL)
        return 0;
    size_t count = json_arr_size(steps);
    if (!json_is_arr(steps) || count > DEPTH_STEPS_MAX) {
        fprintf(stderr, "markets: %s: depth_steps: an array of %d strings at most\n", market->name, DEPTH_STEPS_MAX);
        return -1;
    }
    dec_t last;
    dec_make(&last, 1, market->price_prec);
    for (size_t i = 0; i < count; i++) {
        const char *text;
        if (json_arr_get_str(steps, i, &text) < 0) {
            fprintf(stderr, "markets: %s: depth_steps: item %zu is not a string\n", market->name, i);
            return -1;
        }
        dec_t step;
        if (dec_from_str(&step, text, market->price_prec, DEC_ROUND_DOWN) != 0) {
            fprintf(stderr, "markets: %s: depth_steps: \"%s\" is not a number of at most %d decimals\n",
                    market->name, text, market->price_prec);
            return -1;
        }
        if (dec_cmp(step, last) <= 0) {
            fprintf(stderr, "markets: %s: depth_steps: \"%s\" is not above the one before, or the smallest step of a price\n",
                    market->name, text);
            return -1;
        }
        market->depth_steps[i] = step;
        last = step;
    }
    market->depth_step_count = (int)count;
    return 0;
}

static int load_one(const json_val *node, market_t *market, size_t i)
{
    char *name = NULL, *stock = NULL, *money = NULL, *group = NULL;
    int ret = -1;
    if (!json_is_obj(node)) {
        fprintf(stderr, "markets: item %zu: not an object\n", i);
        return -1;
    }
    if (read_market(node, market, &name, &stock, &money, &group) < 0) {
        fprintf(stderr, "markets: item %zu is wrong\n", i);
        goto out;
    }
    size_t len = strlen(name);
    if (len == 0 || len > MARKET_NAME_MAX_LEN) {
        fprintf(stderr, "markets: item %zu: name \"%s\" is empty or longer than %d\n", i, name, MARKET_NAME_MAX_LEN);
        goto out;
    }
    memcpy(market->name, name, len + 1);
    if (market->id == 0 || market->id > MARKET_ID_MAX) {
        fprintf(stderr, "markets: %s: id must be 1 to %d\n", market->name, MARKET_ID_MAX);
        goto out;
    }
    market->stock = asset_get(stock);
    market->money = asset_get(money);
    if (market->stock == NULL || market->money == NULL || market->stock == market->money) {
        fprintf(stderr, "markets: %s: stock %s and money %s must be two assets of assets.json\n",
                market->name, stock, money);
        goto out;
    }
    if (market->amount_prec < 0 || market->amount_prec > market->stock->prec) {
        fprintf(stderr, "markets: %s: amount_prec %d is not in [0, %d], the prec of %s\n",
                market->name, market->amount_prec, market->stock->prec, market->stock->name);
        goto out;
    }
    if (market->price_prec < 0 || market->price_prec > DEC_MAX_SCALE) {
        fprintf(stderr, "markets: %s: price_prec %d is not in [0, %d]\n", market->name, market->price_prec, DEC_MAX_SCALE);
        goto out;
    }
    char where[MARKET_NAME_MAX_LEN + 64];
    snprintf(where, sizeof(where), "markets: %s.market_order_protect", market->name);
    if (config_check_protect(where, market->protect) < 0)
        goto out;
    if (dec_sign(market->min_amount) <= 0) {
        fprintf(stderr, "markets: %s: min_amount must be > 0\n", market->name);
        goto out;
    }
    if (load_depth_steps(node, market) < 0)
        goto out;
    /* writer: the group of its writer thread, optional */
    if (group) {
        size_t group_len = strlen(group);
        if (group_len == 0 || group_len > WRITER_GROUP_MAX_LEN) {
            fprintf(stderr, "markets: %s: writer \"%s\" is empty or longer than %d\n",
                    market->name, group, WRITER_GROUP_MAX_LEN);
            goto out;
        }
        memcpy(market->writer_group, group, group_len + 1);
    }
    if (dict_find(by_name, market->name) || dict_find(by_id, (void *)(uintptr_t)market->id)) {
        fprintf(stderr, "markets: %s: the name or the id %u is there twice\n", market->name, market->id);
        goto out;
    }

    rwlock_init(&market->lock);
    pthread_spin_init(&market->depth_lock, PTHREAD_PROCESS_PRIVATE);
    /* the microseconds of now: the versions of a book never repeat across
     * restarts, and keep growing as long as it changes less than a
     * million times a second */
    market->book_version = (uint64_t)(nw_loop_now() * 1e6);
    market->status = MARKET_STATUS_NORMAL;
    dec_make(&market->last, 0, market->price_prec);
    if (order_init_market(market) < 0) {
        fprintf(stderr, "markets: %s: out of memory for its book\n", market->name);
        goto out;
    }
    if (dict_add(by_name, market->name, market) == NULL) {
        fprintf(stderr, "markets: %s: out of memory\n", market->name);
        goto out;
    }
    if (dict_add(by_id, (void *)(uintptr_t)market->id, market) == NULL) {
        fprintf(stderr, "markets: %s: out of memory\n", market->name);
        goto out;
    }
    ret = 0;

out:
    free(name);
    free(stock);
    free(money);
    free(group);
    return ret;
}

/* the writer of the group, if a market before the one at `before` has it;
 * -1 if not */
static int group_writer(size_t before, const char *group)
{
    for (size_t i = 0; i < before; i++) {
        if (strcmp(markets[i].writer_group, group) == 0)
            return markets[i].writer;
    }
    return -1;
}

/*
 * The writer thread of each market, for the run only: the binlog and the
 * snapshot know nothing of it, so it may change from one start to the
 * next. Each writer group has one of its own, 0, 1 ... in the order the
 * groups first come in the file, and all its markets go to it; the markets
 * of no group go in turn to the writer_num shared ones after them, by
 * their order too, so that each gets as many.
 */
static int assign_writers(void)
{
    group_count = 0;
    for (size_t i = 0; i < count; i++) {
        if (markets[i].writer_group[0] == '\0')
            continue;
        int writer = group_writer(i, markets[i].writer_group);
        if (writer < 0) {
            writer = group_count;
            group_count++;
        }
        markets[i].writer = writer;
    }
    if (group_count + settings.writer_num > ME_WRITER_MAX) {
        fprintf(stderr, "markets: %d writer groups and writer_num %d shared: more than %d writer threads\n",
                group_count, settings.writer_num, ME_WRITER_MAX);
        return -1;
    }
    int shared = 0;
    for (size_t i = 0; i < count; i++) {
        if (markets[i].writer_group[0] != '\0')
            continue;
        markets[i].writer = group_count + shared % settings.writer_num;
        shared++;
    }
    for (size_t i = 0; i < count; i++) {
        const char *group = markets[i].writer_group[0] != '\0' ? markets[i].writer_group : "shared";
        log_info("market %s (%u): writer %d, %s", markets[i].name, markets[i].id, markets[i].writer, group);
    }
    return 0;
}

int init_market(const char *path)
{
    json_val *root = cfg_load_file(path);
    if (root == NULL)
        return -1;      /* said on stderr */
    int ret = -1;
    if (!json_is_arr(root) || json_arr_size(root) == 0) {
        fprintf(stderr, "markets: %s: an array of markets is expected\n", path);
        goto out;
    }
    count = json_arr_size(root);
    markets = calloc(count, sizeof(market_t));
    if (markets == NULL) {
        fprintf(stderr, "markets: out of memory\n");
        goto out;
    }
    dict_types type = { str_hash, str_compare, NULL, NULL, NULL, NULL };
    by_name = dict_create(&type, (uint32_t)count);
    if (by_name == NULL) {
        fprintf(stderr, "markets: out of memory\n");
        goto out;
    }
    dict_types type_id = { id_hash, id_compare, NULL, NULL, NULL, NULL };
    by_id = dict_create(&type_id, (uint32_t)count);
    if (by_id == NULL) {
        fprintf(stderr, "markets: out of memory\n");
        goto out;
    }
    for (size_t i = 0; i < count; i++) {
        if (load_one(json_arr_get(root, i), &markets[i], i) < 0)
            goto out;
    }
    if (assign_writers() < 0)
        goto out;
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

int market_group_count(void)
{
    return group_count;
}

market_t *market_at(size_t index)
{
    return index < count ? &markets[index] : NULL;
}

size_t market_index(const market_t *market)
{
    return (size_t)(market - markets);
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
