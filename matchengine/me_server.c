/*
 * The rpc server, see me_server.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <unistd.h>
# include <stddef.h>
# include <inttypes.h>

# include "me_server.h"
# include "me_config.h"
# include "me_writer.h"
# include "me_binlog.h"
# include "me_reader.h"
# include "me_asset.h"
# include "ut_define.h"
# include "ut_log.h"
# include "ut_misc.h"

static rpc_svr *svr;
static bool     stopping;
static bool     refusing;           /* the binlog or the output is behind: changes are refused */
static uint64_t refused;            /* changes refused for that, for the status */

/*
 * The IO threads that are handing a request over. The stop sets stopping,
 * then waits for this to be 0: a thread that comes in after sees stopping,
 * one that was in has handed its request over. Both sequentially
 * consistent: the stop sees the count, or the thread sees stopping.
 */
static int      in_hand;

/* the writer of the replies of a thread: made at its first reply, freed
 * by reply_thread_fini when the thread ends */
static __thread json_writer tl_reply;
static __thread bool        tl_reply_ready;

/*
 * Replies.
 */

static const char *error_message(int code)
{
    switch (code) {
    case ERR_INVALID_ARGUMENT:      return "invalid argument";
    case ERR_INTERNAL:              return "internal error";
    case ERR_SERVICE_UNAVAILABLE:   return "service unavailable";
    case ERR_METHOD_NOT_FOUND:      return "method not found";
    case ERR_SERVICE_BUSY:          return "service busy";
    case ERR_BALANCE_NOT_ENOUGH:    return "balance not enough";
    case ERR_AMOUNT_TOO_SMALL:      return "amount too small";
    case ERR_ORDER_NOT_FOUND:       return "order not found";
    case ERR_USER_NOT_MATCH:        return "user not match";
    case ERR_REPEAT_UPDATE:         return "repeat update";
    case ERR_MARKET_SUSPENDED:      return "market suspended";
    case ERR_NO_LIQUIDITY:          return "no liquidity";
    default:                        return "error";
    }
}

static json_writer *thread_writer(void)
{
    if (!tl_reply_ready) {
        json_writer_init(&tl_reply, 0);
        tl_reply_ready = true;
    }
    json_writer_reset(&tl_reply);
    return &tl_reply;
}

void reply_thread_fini(void)
{
    if (!tl_reply_ready)
        return;
    json_writer_clear(&tl_reply);
    tl_reply_ready = false;
}

static void send_body(uint64_t ses_id, uint32_t command, uint32_t sequence, uint64_t req_id, int code,
        const char *body, size_t size)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = command;
    pkg.pkg_type = RPC_PKG_TYPE_REPLY;
    pkg.result = (uint32_t)code;
    pkg.sequence = sequence;
    pkg.req_id = req_id;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)size;
    if (rpc_svr_send(svr, ses_id, &pkg) < 0)
        log_debug("reply to connection %"PRIu64" not sent: gone or its queue is full", ses_id);
}

static void send_writer(uint64_t ses_id, uint32_t command, uint32_t sequence, uint64_t req_id, int code, json_writer *w)
{
    size_t len;
    const char *text = json_writer_data(w, &len);
    if (text == NULL) {
        log_error("reply of command %u can't be written: %d", command, json_writer_error(w));
        return;
    }
    send_body(ses_id, command, sequence, req_id, code, text, len);
}

static void error_to(uint64_t ses_id, uint32_t command, uint32_t sequence, uint64_t req_id, int code)
{
    json_writer *w = thread_writer();
    json_begin_obj(w);
    json_add_obj(w, "error");
    json_add_int(w, "code", code);
    json_add_str(w, "message", error_message(code));
    json_end_obj(w);
    json_add_null(w, "result");
    json_add_uint(w, "id", req_id);
    json_end_obj(w);
    send_writer(ses_id, command, sequence, req_id, code, w);
}

/*
 * A reply handed to the IO thread of its connection: the writer copies the
 * values, the IO thread puts them into JSON and a packet (on_hub_send).
 */
enum { HUB_ERROR = 1, HUB_SUCCESS, HUB_ORDER };

typedef struct hub_reply {
    uint32_t kind;
    uint32_t command;
    uint32_t sequence;
    int32_t  code;
    uint64_t req_id;
    order_t  order;
} hub_reply;

/* a reply of a writer while it waits for the binlog (me_writer.h) */
typedef struct deferred_reply {
    uint64_t  ses_id;
    hub_reply reply;
} deferred_reply;

static int hub_send(const me_task *task, uint32_t kind, int code, const order_t *order)
{
    deferred_reply d;
    hub_reply *r = &d.reply;
    size_t size = offsetof(hub_reply, order);
    d.ses_id = task->ses_id;
    r->kind = kind;
    r->command = task->command;
    r->sequence = task->sequence;
    r->code = code;
    r->req_id = task->req_id;
    if (order) {
        r->order = *order;
        size = sizeof(hub_reply);
    }
    /* on a writer, once the binlog holds the request */
    if (writer_defer(WRITER_DEFER_REPLY, &d, offsetof(deferred_reply, reply) + size))
        return 0;
    return rpc_hub_send(svr, task->ses_id, r, size);
}

void reply_release(const void *data, size_t size)
{
    const deferred_reply *d = data;
    size_t reply_size = size - offsetof(deferred_reply, reply);
    if (rpc_hub_send(svr, d->ses_id, &d->reply, reply_size) < 0)
        log_debug("reply to connection %"PRIu64" not sent: gone or its queue is full", d->ses_id);
}

void reply_release_failed(const void *data, size_t size)
{
    const deferred_reply *d = data;
    hub_reply r = d->reply;
    r.kind = HUB_ERROR;
    r.code = ERR_SERVICE_UNAVAILABLE;
    if (rpc_hub_send(svr, d->ses_id, &r, offsetof(hub_reply, order)) < 0)
        log_debug("reply to connection %"PRIu64" not sent: gone or its queue is full", d->ses_id);
}

/* a reply without error: its result written by `result` */
static void success_to(nw_ses *ses, const hub_reply *r, void (*result)(json_writer *w, const hub_reply *r))
{
    json_writer *w = thread_writer();
    json_begin_obj(w);
    json_add_null(w, "error");
    json_put_key(w, "result");
    result(w, r);
    json_add_uint(w, "id", r->req_id);
    json_end_obj(w);
    size_t len;
    const char *text = json_writer_data(w, &len);
    if (text == NULL)
        return;
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = r->command;
    pkg.pkg_type = RPC_PKG_TYPE_REPLY;
    pkg.sequence = r->sequence;
    pkg.req_id = r->req_id;
    pkg.body = (void *)text;
    pkg.body_size = (uint32_t)len;
    rpc_send(ses, &pkg);
}

static void result_success(json_writer *w, const hub_reply *r)
{
    json_put_str(w, "success");
}

static void result_order(json_writer *w, const hub_reply *r)
{
    write_order(w, &r->order);
}

static void on_hub_send(nw_ses *ses, const void *data, size_t size)
{
    const hub_reply *r = data;
    switch (r->kind) {
    case HUB_ERROR:
        error_to(ses->id, r->command, r->sequence, r->req_id, r->code);
        break;
    case HUB_SUCCESS:
        success_to(ses, r, result_success);
        break;
    case HUB_ORDER:
        success_to(ses, r, result_order);
        break;
    default:
        break;
    }
}

void reply_error(const me_task *task, int code)
{
    if (hub_send(task, HUB_ERROR, code, NULL) < 0)
        log_debug("reply to connection %"PRIu64" not sent: gone or its queue is full", task->ses_id);
}

void reply_order(const me_task *task, const order_t *order)
{
    if (hub_send(task, HUB_ORDER, 0, order) < 0)
        log_debug("reply to connection %"PRIu64" not sent: gone or its queue is full", task->ses_id);
}

json_writer *reply_begin(void)
{
    json_writer *w = thread_writer();
    json_begin_obj(w);
    json_add_null(w, "error");
    json_put_key(w, "result");
    return w;
}

void reply_end(const me_task *task, json_writer *w)
{
    json_add_uint(w, "id", task->req_id);
    json_end_obj(w);
    send_writer(task->ses_id, task->command, task->sequence, task->req_id, 0, w);
}

void reply_success(const me_task *task)
{
    if (hub_send(task, HUB_SUCCESS, 0, NULL) < 0)
        log_debug("reply to connection %"PRIu64" not sent: gone or its queue is full", task->ses_id);
}

void write_order(json_writer *w, const order_t *o)
{
    json_begin_obj(w);
    json_add_uint(w, "id", o->id);
    json_add_uint(w, "market_id", o->market->id);
    json_add_str(w, "market", o->market->name);
    json_add_uint(w, "user", o->user_id);
    json_add_int(w, "type", o->type);
    json_add_int(w, "side", o->side);
    json_add_real(w, "ctime", o->create_time);
    json_add_real(w, "mtime", o->update_time);
    json_add_str(w, "price", dec_str(o->price, false));
    json_add_str(w, "amount", dec_str(o->amount, false));
    json_add_str(w, "left", dec_str(o->left, false));
    json_add_str(w, "frozen", dec_str(o->frozen, false));
    json_add_str(w, "filled_stock", dec_str(o->filled_stock, false));
    json_add_str(w, "filled_money", dec_str(o->filled_money, false));
    json_add_str(w, "money_fee", dec_str(o->money_fee, false));
    json_add_str(w, "stock_fee", dec_str(o->stock_fee, false));
    json_add_str(w, "source", o->source);
    json_end_obj(w);
}

/*
 * Parameters. Each returns 0, or -1 if the parameter is missing or wrong.
 */

static int get_uint32(const json_val *params, size_t i, uint32_t *out)
{
    uint64_t v;
    if (json_arr_get_uint(params, i, &v) < 0 || v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int get_name(const json_val *params, size_t i, char *out, size_t size)
{
    const char *s;
    if (json_arr_get_str(params, i, &s) < 0)
        return -1;
    size_t len = json_get_len(json_arr_get(params, i));
    if (len >= size || strlen(s) != len)
        return -1;
    memcpy(out, s, len + 1);
    return 0;
}

/* a market or an asset, by its id */
static market_t *get_market(const json_val *params, size_t i)
{
    uint32_t id;
    if (get_uint32(params, i, &id) < 0)
        return NULL;
    return market_get_id(id);
}

static const asset_t *get_asset(const json_val *params, size_t i)
{
    uint32_t id;
    if (get_uint32(params, i, &id) < 0)
        return NULL;
    return asset_get_id(id);
}

/* a decimal string, as a dec_t of scale prec: a nonzero decimal past prec
 * is an error, zeros past it are not ("1.2300" at prec 2);
 * |coef| <= ME_MAX_COEF */
static int get_dec(const json_val *params, size_t i, int prec, dec_t *out)
{
    const char *s;
    if (json_arr_get_str(params, i, &s) < 0)
        return -1;
    size_t len = json_get_len(json_arr_get(params, i));
    dec_t d;
    int rc = dec_from_strn(&d, s, len, prec, DEC_ROUND_DOWN);
    if (rc < 0)
        return -1;      /* not a number, or too large */
    if (rc == 1)
        return -1;      /* more decimals than prec */
    if (d.coef > ME_MAX_COEF || d.coef < -ME_MAX_COEF)
        return -1;
    *out = d;
    return 0;
}

/*
 * The checks of each request, into a task.
 */

/* an optional parameter: there, and not null */
static bool has_param(const json_val *params, size_t i)
{
    const json_val *v = json_arr_get(params, i);
    return v != NULL && !json_is_null(v);
}

static int check_asset_update(const json_val *params, me_task *t)
{
    /* user_id, asset_id, business, business_id, change[, detail] */

    /* user_id */
    if (get_uint32(params, 0, &t->user_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* asset_id: an asset of assets.json */
    t->asset = get_asset(params, 1);
    if (t->asset == NULL)
        return ERR_INVALID_ARGUMENT;

    /* business: a name, "deposit" say */
    if (get_name(params, 2, t->funds.business, sizeof(t->funds.business)) < 0)
        return ERR_INVALID_ARGUMENT;

    /* business_id: the same business and id are done once only */
    if (json_arr_get_uint(params, 3, &t->funds.business_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* change: signed, not 0, at most the decimals of the asset */
    if (get_dec(params, 4, t->asset->prec, &t->funds.amount) < 0)
        return ERR_INVALID_ARGUMENT;
    if (dec_is_zero(t->funds.amount))
        return ERR_INVALID_ARGUMENT;

    /* detail: optional, any JSON, kept as its text for the history */
    if (has_param(params, 5)) {
        json_writer w;
        json_writer_init_buf(&w, t->tail, ME_TASK_TAIL_MAX, 0);
        json_put_val(&w, json_arr_get(params, 5));
        size_t len;
        if (json_writer_data(&w, &len) == NULL)
            return ERR_INVALID_ARGUMENT;        /* longer than ME_TASK_TAIL_MAX */
        t->tail_len = (uint32_t)len;
    }
    return 0;
}

static int check_put_limit(const json_val *params, me_task *t)
{
    /* user_id, market_id, side, amount, price[, source[, option]] */

    /* user_id: not the system user, who gets the fees */
    if (get_uint32(params, 0, &t->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    if (t->user_id == SYSTEM_USER)
        return ERR_INVALID_ARGUMENT;

    /* market_id: a market of markets.json */
    market_t *m = get_market(params, 1);
    if (m == NULL)
        return ERR_INVALID_ARGUMENT;
    t->market = m;

    /* side: 1 ask, 2 bid */
    if (get_uint32(params, 2, &t->put.side) < 0)
        return ERR_INVALID_ARGUMENT;
    if (t->put.side != MARKET_ORDER_SIDE_ASK && t->put.side != MARKET_ORDER_SIDE_BID)
        return ERR_INVALID_ARGUMENT;

    /* amount: of the stock, > 0, at most amount_prec decimals, at least min_amount */
    if (get_dec(params, 3, m->amount_prec, &t->put.amount) < 0)
        return ERR_INVALID_ARGUMENT;
    if (dec_sign(t->put.amount) <= 0)
        return ERR_INVALID_ARGUMENT;
    if (dec_cmp(t->put.amount, m->min_amount) < 0)
        return ERR_AMOUNT_TOO_SMALL;

    /* price: in the money, > 0, at most price_prec decimals */
    if (get_dec(params, 4, m->price_prec, &t->put.price) < 0)
        return ERR_INVALID_ARGUMENT;
    if (dec_sign(t->put.price) <= 0)
        return ERR_INVALID_ARGUMENT;

    /* source: optional, a name, kept in the order */
    if (has_param(params, 5) && get_name(params, 5, t->put.source, sizeof(t->put.source)) < 0)
        return ERR_INVALID_ARGUMENT;

    /* option: optional, for later */
    if (has_param(params, 6) && get_uint32(params, 6, &t->put.option) < 0)
        return ERR_INVALID_ARGUMENT;

    /* the amount in the stock, and the value in the money, stay far from
     * an overflow: nothing that follows can make one */
    dec_t stock;
    if (dec_rescale(&stock, t->put.amount, m->stock->prec, DEC_ROUND_DOWN) < 0)
        return ERR_INVALID_ARGUMENT;
    if (stock.coef > ME_MAX_COEF)
        return ERR_INVALID_ARGUMENT;
    dec_t value;
    if (dec_mul(&value, t->put.price, t->put.amount, m->money->prec, DEC_ROUND_UP) < 0)
        return ERR_INVALID_ARGUMENT;
    if (value.coef > ME_MAX_COEF)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_put_market(const json_val *params, me_task *t)
{
    /* user_id, market_id, side, amount[, source[, option]] */

    /* user_id: not the system user, who gets the fees */
    if (get_uint32(params, 0, &t->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    if (t->user_id == SYSTEM_USER)
        return ERR_INVALID_ARGUMENT;

    /* market_id: a market of markets.json */
    market_t *m = get_market(params, 1);
    if (m == NULL)
        return ERR_INVALID_ARGUMENT;
    t->market = m;

    /* side: 1 ask, 2 bid */
    if (get_uint32(params, 2, &t->put.side) < 0)
        return ERR_INVALID_ARGUMENT;
    if (t->put.side != MARKET_ORDER_SIDE_ASK && t->put.side != MARKET_ORDER_SIDE_BID)
        return ERR_INVALID_ARGUMENT;

    /* amount: an ask sells this much of the stock (amount_prec decimals, at
     * least min_amount); a bid spends this much of the money (its decimals,
     * > 0). Either far from an overflow */
    if (t->put.side == MARKET_ORDER_SIDE_ASK) {
        if (get_dec(params, 3, m->amount_prec, &t->put.amount) < 0)
            return ERR_INVALID_ARGUMENT;
        if (dec_sign(t->put.amount) <= 0)
            return ERR_INVALID_ARGUMENT;
        if (dec_cmp(t->put.amount, m->min_amount) < 0)
            return ERR_AMOUNT_TOO_SMALL;
        dec_t stock;
        if (dec_rescale(&stock, t->put.amount, m->stock->prec, DEC_ROUND_DOWN) < 0)
            return ERR_INVALID_ARGUMENT;
        if (stock.coef > ME_MAX_COEF)
            return ERR_INVALID_ARGUMENT;
    } else {
        if (get_dec(params, 3, m->money->prec, &t->put.amount) < 0)
            return ERR_INVALID_ARGUMENT;
        if (dec_sign(t->put.amount) <= 0)
            return ERR_INVALID_ARGUMENT;
        if (t->put.amount.coef > ME_MAX_COEF)
            return ERR_INVALID_ARGUMENT;
    }
    dec_make(&t->put.price, 0, m->price_prec);

    /* source: optional, a name, kept in the order */
    if (has_param(params, 4) && get_name(params, 4, t->put.source, sizeof(t->put.source)) < 0)
        return ERR_INVALID_ARGUMENT;

    /* option: optional, for later */
    if (has_param(params, 5) && get_uint32(params, 5, &t->put.option) < 0)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_asset_query(const json_val *params, me_task *t)
{
    /* user_id[, asset_id ...] */

    /* user_id */
    if (get_uint32(params, 0, &t->user_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* asset_id ...: optional, none for all of them; their ids go in the tail */
    size_t n = json_arr_size(params) - 1;
    if (n * sizeof(uint32_t) > ME_TASK_TAIL_MAX)
        return ERR_INVALID_ARGUMENT;
    uint32_t *ids = (uint32_t *)t->tail;
    for (size_t i = 0; i < n; i++) {
        const asset_t *a = get_asset(params, i + 1);
        if (a == NULL)
            return ERR_INVALID_ARGUMENT;
        ids[i] = a->id;
    }
    t->query.count = (uint32_t)n;
    t->tail_len = (uint32_t)(n * sizeof(uint32_t));
    return 0;
}

static int check_cancel(const json_val *params, me_task *t)
{
    /* user_id, market_id, order_id */

    /* user_id: the owner of the order */
    if (get_uint32(params, 0, &t->user_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* market_id */
    t->market = get_market(params, 1);
    if (t->market == NULL)
        return ERR_INVALID_ARGUMENT;

    /* order_id */
    if (json_arr_get_uint(params, 2, &t->order.order_id) < 0)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_depth(const json_val *params, me_task *t)
{
    /* market_id, limit[, interval[, version]] */

    /* market_id */
    t->market = get_market(params, 0);
    if (t->market == NULL)
        return ERR_INVALID_ARGUMENT;

    /* limit: the levels of a side, 1 to 1000 */
    if (get_uint32(params, 1, &t->depth.limit) < 0)
        return ERR_INVALID_ARGUMENT;
    if (t->depth.limit == 0 || t->depth.limit > 1000)
        return ERR_INVALID_ARGUMENT;

    /* interval: optional, the step of prices to merge into, >= 0; 0 for none */
    dec_make(&t->depth.interval, 0, t->market->price_prec);
    if (has_param(params, 2)) {
        if (get_dec(params, 2, t->market->price_prec, &t->depth.interval) < 0)
            return ERR_INVALID_ARGUMENT;
        if (dec_sign(t->depth.interval) < 0)
            return ERR_INVALID_ARGUMENT;
    }

    /* version: optional, the one the asker has */
    if (has_param(params, 3)) {
        if (json_arr_get_uint(params, 3, &t->depth.version) < 0)
            return ERR_INVALID_ARGUMENT;
        t->depth.has_version = true;
    }
    return 0;
}

static int check_pending(const json_val *params, me_task *t)
{
    /* user_id, market_id, offset, limit */

    /* user_id */
    if (get_uint32(params, 0, &t->user_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* market_id */
    t->market = get_market(params, 1);
    if (t->market == NULL)
        return ERR_INVALID_ARGUMENT;

    /* offset: the orders to skip, newest first */
    if (json_arr_get_uint(params, 2, &t->pending.offset) < 0)
        return ERR_INVALID_ARGUMENT;

    /* limit: 1 to 100 */
    if (get_uint32(params, 3, &t->pending.limit) < 0)
        return ERR_INVALID_ARGUMENT;
    if (t->pending.limit == 0 || t->pending.limit > 100)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_pending_detail(const json_val *params, me_task *t)
{
    /* market_id, order_id */

    /* market_id */
    t->market = get_market(params, 0);
    if (t->market == NULL)
        return ERR_INVALID_ARGUMENT;

    /* order_id */
    if (json_arr_get_uint(params, 1, &t->order.order_id) < 0)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_market_status(const json_val *params, me_task *t)
{
    /* market_id */
    t->market = get_market(params, 0);
    if (t->market == NULL)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

/* asset.list and market.list: what never changes, answered here */
static void reply_asset_list(const me_task *t)
{
    json_writer *w = reply_begin();
    json_begin_arr(w);
    for (size_t i = 0; i < asset_count(); i++) {
        const asset_t *a = asset_at(i);
        json_begin_obj(w);
        json_add_str(w, "name", a->name);
        json_add_uint(w, "id", a->id);
        json_add_int(w, "prec", a->prec);
        json_end_obj(w);
    }
    json_end_arr(w);
    reply_end(t, w);
}

static void reply_market_list(const me_task *t)
{
    json_writer *w = reply_begin();
    json_begin_arr(w);
    for (size_t i = 0; i < market_count(); i++) {
        const market_t *m = market_at(i);
        json_begin_obj(w);
        json_add_uint(w, "id", m->id);
        json_add_str(w, "name", m->name);
        json_add_uint(w, "stock_id", m->stock->id);
        json_add_str(w, "stock", m->stock->name);
        json_add_uint(w, "money_id", m->money->id);
        json_add_str(w, "money", m->money->name);
        json_add_int(w, "stock_prec", m->stock->prec);
        json_add_int(w, "money_prec", m->money->prec);
        json_add_int(w, "price_prec", m->price_prec);
        json_add_int(w, "amount_prec", m->amount_prec);
        json_add_str(w, "min_amount", dec_str(m->min_amount, false));
        json_end_obj(w);
    }
    json_end_arr(w);
    reply_end(t, w);
}

static void handle_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->pkg_type != RPC_PKG_TYPE_REQUEST)
        return;

    char buf[sizeof(me_task) + ME_TASK_TAIL_MAX];
    me_task *t = (me_task *)buf;
    memset(t, 0, sizeof(me_task));
    t->type = TASK_REQUEST;
    t->command = pkg->command;
    t->ses_id = ses->id;
    t->sequence = pkg->sequence;
    t->req_id = pkg->req_id;

    if (__atomic_load_n(&stopping, __ATOMIC_SEQ_CST)) {
        reply_error(t, ERR_SERVICE_UNAVAILABLE);
        return;
    }

    json_err err;
    json_val *params = json_parse(pkg->body ? pkg->body : "", pkg->body_size, 0, &err);
    if (params == NULL || !json_is_arr(params)) {
        json_free(params);
        reply_error(t, ERR_INVALID_ARGUMENT);
        return;
    }

    int ret = 0;
    bool write = false;     /* to a writer, by user; else to a reader */
    switch (pkg->command) {
    case CMD_ASSET_LIST:
        reply_asset_list(t);
        goto out;
    case CMD_MARKET_LIST:
        reply_market_list(t);
        goto out;
    case CMD_ASSET_QUERY:
        ret = check_asset_query(params, t);
        break;
    case CMD_ASSET_UPDATE:
        ret = check_asset_update(params, t);
        write = true;
        break;
    case CMD_ORDER_PUT_LIMIT:
        ret = check_put_limit(params, t);
        write = true;
        break;
    case CMD_ORDER_PUT_MARKET:
        ret = check_put_market(params, t);
        write = true;
        break;
    case CMD_ORDER_CANCEL:
        ret = check_cancel(params, t);
        write = true;
        break;
    case CMD_ORDER_DEPTH:
        ret = check_depth(params, t);
        break;
    case CMD_ORDER_PENDING:
        ret = check_pending(params, t);
        break;
    case CMD_ORDER_PENDING_DETAIL:
        ret = check_pending_detail(params, t);
        break;
    case CMD_MARKET_STATUS:
        ret = check_market_status(params, t);
        break;
    default:
        ret = ERR_METHOD_NOT_FOUND;
        break;
    }

    if (ret != 0) {
        reply_error(t, ret);
        goto out;
    }
    if (write && binlog_broken()) {
        /* a change that could not be written: lost on a restart */
        reply_error(t, ERR_SERVICE_UNAVAILABLE);
        goto out;
    }
    if (write && __atomic_load_n(&refusing, __ATOMIC_RELAXED)) {
        /* the binlog or the output is behind: try again a moment later */
        __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
        reply_error(t, ERR_SERVICE_BUSY);
        goto out;
    }
    size_t size = sizeof(me_task) + t->tail_len;
    int posted;
    if (write && t->command == CMD_ASSET_UPDATE)
        posted = writer_post_user(t->user_id, t, size);
    else if (write)
        posted = writer_post_market(t->market, t, size);    /* an order: the writer of its market */
    else
        posted = reader_post(t, size);
    if (posted < 0)
        reply_error(t, ERR_SERVICE_BUSY);

out:
    json_free(params);
}

static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    __atomic_add_fetch(&in_hand, 1, __ATOMIC_SEQ_CST);
    handle_pkg(ses, pkg);
    __atomic_sub_fetch(&in_hand, 1, __ATOMIC_SEQ_CST);
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    log_error("rpc: connection %"PRIu64": %s", ses ? ses->id : 0, msg);
}

static void on_io_thread_stop(rpc_svr *s, uint32_t index)
{
    reply_thread_fini();
}

int init_server(void)
{
    rpc_svr_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_recv_pkg;
    type.on_error_msg = on_error_msg;
    type.on_hub_send = on_hub_send;
    type.on_thread_stop = on_io_thread_stop;
    svr = rpc_svr_create(&settings.svr, &type, NULL);
    if (svr == NULL)
        return -1;
    return rpc_svr_start(svr);
}

void server_refuse_writes(bool refuse, const char *why)
{
    bool was = __atomic_exchange_n(&refusing, refuse, __ATOMIC_RELAXED);
    if (refuse && !was)
        log_warn("changes are refused (busy): %s", why);
    if (!refuse && was)
        log_warn("changes are taken again");
}

uint64_t server_refused(void)
{
    return __atomic_load_n(&refused, __ATOMIC_RELAXED);
}

void stop_server(void)
{
    __atomic_store_n(&stopping, true, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&in_hand, __ATOMIC_SEQ_CST) > 0)
        usleep(100);
    if (svr)
        rpc_svr_stop(svr);
}

void fini_server(void)
{
    if (svr) {
        rpc_svr_stop(svr);
        rpc_svr_release(svr);
        svr = NULL;
    }
}
