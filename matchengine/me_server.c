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
# include "me_message.h"
# include "me_config.h"
# include "me_writer.h"
# include "me_binlog.h"
# include "me_reader.h"
# include "me_asset.h"
# include "ut_define.h"
# include "nw_log.h"
# include "ut_misc.h"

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

static rpc_svr *svr;
static bool     stopping;
static bool     refusing;           /* the binlog or the output is behind: changes are refused */
static uint64_t refused;            /* changes refused so, for the status */

/*
 * The IO threads that are handing a request over. The stop sets stopping,
 * then waits for this to be 0: a thread that comes in after sees stopping,
 * one that was in has handed its request over. Both sequentially
 * consistent: the stop sees the count, or the thread sees stopping.
 */
static int      in_hand;

/* the JSON writer of the replies of a thread: made at its first reply,
 * freed by reply_thread_fini when the thread ends */
static __thread json_writer tl_reply;
static __thread bool        tl_reply_ready;

/*
 * Replies.
 */

const char *reply_error_text(int code)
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

static json_writer *thread_json(void)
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

static void send_json(uint64_t ses_id, uint32_t command, uint32_t sequence, uint64_t req_id, int code, json_writer *w)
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
    json_writer *w = thread_json();
    json_begin_obj(w);
    json_add_obj(w, "error");
    json_add_int(w, "code", code);
    json_add_str(w, "message", reply_error_text(code));
    json_end_obj(w);
    json_add_null(w, "result");
    json_add_uint(w, "id", req_id);
    json_end_obj(w);
    send_json(ses_id, command, sequence, req_id, code, w);
}

/* the values of a reply to the IO thread of its connection */
static void post_reply(uint64_t ses_id, const hub_reply *r, size_t size)
{
    if (rpc_hub_send(svr, ses_id, r, size) < 0)
        log_debug("reply to connection %"PRIu64" not sent: gone or its queue is full", ses_id);
}

/* a reply of the values: from a writer once the binlog holds the request
 * (writer_defer), from any other thread at once */
static void send_reply_values(const me_task *task, uint32_t kind, int code, const order_t *order)
{
    deferred_reply deferred;
    hub_reply *values = &deferred.reply;
    size_t size = offsetof(hub_reply, order);
    deferred.ses_id = task->ses_id;
    values->kind = kind;
    values->command = task->command;
    values->sequence = task->sequence;
    values->code = code;
    values->req_id = task->req_id;
    if (order) {
        values->order = *order;
        size = sizeof(hub_reply);
    }
    if (writer_defer(WRITER_DEFER_REPLY, &deferred, offsetof(deferred_reply, reply) + size))
        return;
    post_reply(task->ses_id, values, size);
}

void reply_release(const void *data, size_t size)
{
    const deferred_reply *d = data;
    post_reply(d->ses_id, &d->reply, size - offsetof(deferred_reply, reply));
}

void reply_release_failed(const void *data, size_t size)
{
    const deferred_reply *d = data;
    hub_reply r = d->reply;
    r.kind = HUB_ERROR;
    r.code = ERR_SERVICE_UNAVAILABLE;
    post_reply(d->ses_id, &r, offsetof(hub_reply, order));
}

/* a reply without error: its result written by `result` */
static void success_to(nw_ses *ses, const hub_reply *reply, void (*result)(json_writer *json, const hub_reply *reply))
{
    json_writer *json = thread_json();
    json_begin_obj(json);
    json_add_null(json, "error");
    json_put_key(json, "result");
    result(json, reply);
    json_add_uint(json, "id", reply->req_id);
    json_end_obj(json);
    size_t len;
    const char *text = json_writer_data(json, &len);
    if (text == NULL) {
        log_error("reply of command %u can't be written: %d", reply->command, json_writer_error(json));
        return;
    }
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = reply->command;
    pkg.pkg_type = RPC_PKG_TYPE_REPLY;
    pkg.sequence = reply->sequence;
    pkg.req_id = reply->req_id;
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
    send_reply_values(task, HUB_ERROR, code, NULL);
}

void reply_order(const me_task *task, const order_t *order)
{
    send_reply_values(task, HUB_ORDER, 0, order);
}

json_writer *reply_begin(void)
{
    json_writer *w = thread_json();
    json_begin_obj(w);
    json_add_null(w, "error");
    json_put_key(w, "result");
    return w;
}

void reply_end(const me_task *task, json_writer *w)
{
    json_add_uint(w, "id", task->req_id);
    json_end_obj(w);
    send_json(task->ses_id, task->command, task->sequence, task->req_id, 0, w);
}

void reply_success(const me_task *task)
{
    send_reply_values(task, HUB_SUCCESS, 0, NULL);
}

/* the fields of an order, in an object that is open */
static void write_order_fields(json_writer *json, const order_t *order)
{
    json_add_uint(json, "id", order->id);
    json_add_uint(json, "market_id", order->market->id);
    json_add_str(json, "market", order->market->name);
    json_add_uint(json, "user", order->user_id);
    json_add_int(json, "type", order->type);
    json_add_int(json, "side", order->side);
    json_add_real(json, "ctime", order->create_time);
    json_add_real(json, "mtime", order->update_time);
    json_add_str(json, "price", dec_str(order->price, false));
    json_add_str(json, "amount", dec_str(order->amount, false));
    json_add_str(json, "left", dec_str(order->left, false));
    json_add_str(json, "frozen", dec_str(order->frozen, false));
    json_add_str(json, "filled_stock", dec_str(order->filled_stock, false));
    json_add_str(json, "filled_money", dec_str(order->filled_money, false));
    json_add_str(json, "money_fee", dec_str(order->money_fee, false));
    json_add_str(json, "stock_fee", dec_str(order->stock_fee, false));
    json_add_str(json, "source", order->source);
}

void write_order(json_writer *json, const order_t *order)
{
    json_begin_obj(json);
    write_order_fields(json, order);
    json_end_obj(json);
}

void write_order_detail(json_writer *json, const order_t *order, bool finished)
{
    json_begin_obj(json);
    write_order_fields(json, order);
    json_add_bool(json, "finished", finished);
    json_end_obj(json);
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

static int check_asset_update(const json_val *params, me_task *task)
{
    /* user_id, asset_id, business, business_id, change[, detail] */

    /* user_id */
    if (get_uint32(params, 0, &task->user_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* asset_id: an asset of assets.json */
    task->asset = get_asset(params, 1);
    if (task->asset == NULL)
        return ERR_INVALID_ARGUMENT;

    /* business: a name, "deposit" say */
    if (get_name(params, 2, task->funds.business, sizeof(task->funds.business)) < 0)
        return ERR_INVALID_ARGUMENT;

    /* business_id: the same business and id are done once only */
    if (json_arr_get_uint(params, 3, &task->funds.business_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* change: signed, not 0, at most the decimals of the asset */
    if (get_dec(params, 4, task->asset->prec, &task->funds.amount) < 0)
        return ERR_INVALID_ARGUMENT;
    if (dec_is_zero(task->funds.amount))
        return ERR_INVALID_ARGUMENT;

    /* detail: optional, any JSON, kept as its text for the history */
    if (has_param(params, 5)) {
        json_writer w;
        json_writer_init_buf(&w, task->tail, ME_TASK_TAIL_MAX, 0);
        json_put_val(&w, json_arr_get(params, 5));
        size_t len;
        if (json_writer_data(&w, &len) == NULL)
            return ERR_INVALID_ARGUMENT;        /* longer than ME_TASK_TAIL_MAX */
        task->tail_len = (uint32_t)len;
    }
    return 0;
}

/* the first parameters of an order: user_id, market_id, side */
static int check_order_who(const json_val *params, me_task *task)
{
    /* user_id: not the system user, who gets the fees */
    if (get_uint32(params, 0, &task->user_id) < 0)
        return ERR_INVALID_ARGUMENT;
    if (task->user_id == SYSTEM_USER)
        return ERR_INVALID_ARGUMENT;

    /* market_id: a market of markets.json */
    task->market = get_market(params, 1);
    if (task->market == NULL)
        return ERR_INVALID_ARGUMENT;

    /* side: 1 ask, 2 bid */
    if (get_uint32(params, 2, &task->put.side) < 0)
        return ERR_INVALID_ARGUMENT;
    if (task->put.side != MARKET_ORDER_SIDE_ASK && task->put.side != MARKET_ORDER_SIDE_BID)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

/* an amount of the stock at params[i]: > 0, at most amount_prec decimals,
 * at least min_amount, and in the stock far from an overflow */
static int check_stock_amount(const json_val *params, size_t i, const market_t *m, dec_t *amount)
{
    if (get_dec(params, i, m->amount_prec, amount) < 0)
        return ERR_INVALID_ARGUMENT;
    if (dec_sign(*amount) <= 0)
        return ERR_INVALID_ARGUMENT;
    if (dec_cmp(*amount, m->min_amount) < 0)
        return ERR_AMOUNT_TOO_SMALL;
    dec_t stock;
    if (dec_rescale(&stock, *amount, m->stock->prec, DEC_ROUND_DOWN) < 0)
        return ERR_INVALID_ARGUMENT;
    if (stock.coef > ME_MAX_COEF)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

/* the last parameters of an order, both optional: source at params[i],
 * option after it */
static int check_order_extra(const json_val *params, size_t i, me_task *t)
{
    /* source: a name, kept in the order */
    if (has_param(params, i) && get_name(params, i, t->put.source, sizeof(t->put.source)) < 0)
        return ERR_INVALID_ARGUMENT;

    /* option: for later */
    if (has_param(params, i + 1) && get_uint32(params, i + 1, &t->put.option) < 0)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_put_limit(const json_val *params, me_task *task)
{
    /* user_id, market_id, side, amount, price[, source[, option]] */
    int ret = check_order_who(params, task);
    if (ret != 0)
        return ret;
    const market_t *market = task->market;

    /* amount: of the stock */
    ret = check_stock_amount(params, 3, market, &task->put.amount);
    if (ret != 0)
        return ret;

    /* price: in the money, > 0, at most price_prec decimals */
    if (get_dec(params, 4, market->price_prec, &task->put.price) < 0)
        return ERR_INVALID_ARGUMENT;
    if (dec_sign(task->put.price) <= 0)
        return ERR_INVALID_ARGUMENT;

    ret = check_order_extra(params, 5, task);
    if (ret != 0)
        return ret;

    /* the value in the money stays far from an overflow: nothing that
     * follows can make one */
    dec_t value;
    if (dec_mul(&value, task->put.price, task->put.amount, market->money->prec, DEC_ROUND_UP) < 0)
        return ERR_INVALID_ARGUMENT;
    if (value.coef > ME_MAX_COEF)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_put_market(const json_val *params, me_task *task)
{
    /* user_id, market_id, side, amount[, source[, option]] */
    int ret = check_order_who(params, task);
    if (ret != 0)
        return ret;
    const market_t *m = task->market;

    /* amount: an ask sells this much of the stock; a bid spends this much
     * of the money: > 0, at most its decimals, far from an overflow */
    if (task->put.side == MARKET_ORDER_SIDE_ASK) {
        ret = check_stock_amount(params, 3, m, &task->put.amount);
        if (ret != 0)
            return ret;
    } else {
        if (get_dec(params, 3, m->money->prec, &task->put.amount) < 0)
            return ERR_INVALID_ARGUMENT;
        if (dec_sign(task->put.amount) <= 0)
            return ERR_INVALID_ARGUMENT;
        if (task->put.amount.coef > ME_MAX_COEF)
            return ERR_INVALID_ARGUMENT;
    }

    return check_order_extra(params, 4, task);
}

static int check_asset_query(const json_val *params, me_task *task)
{
    /* user_id[, asset_id ...] */

    /* user_id */
    if (get_uint32(params, 0, &task->user_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* asset_id ...: optional, none for all of them; their ids go in the tail */
    size_t count = json_arr_size(params) - 1;
    if (count * sizeof(uint32_t) > ME_TASK_TAIL_MAX)
        return ERR_INVALID_ARGUMENT;
    uint32_t *ids = (uint32_t *)task->tail;
    for (size_t i = 0; i < count; i++) {
        const asset_t *a = get_asset(params, i + 1);
        if (a == NULL)
            return ERR_INVALID_ARGUMENT;
        ids[i] = a->id;
    }
    task->query.count = (uint32_t)count;
    task->tail_len = (uint32_t)(count * sizeof(uint32_t));
    return 0;
}

static int check_cancel(const json_val *params, me_task *task)
{
    /* user_id, market_id, order_id */

    /* user_id: the owner of the order */
    if (get_uint32(params, 0, &task->user_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* market_id */
    task->market = get_market(params, 1);
    if (task->market == NULL)
        return ERR_INVALID_ARGUMENT;

    /* order_id */
    if (json_arr_get_uint(params, 2, &task->order.order_id) < 0)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_depth(const json_val *params, me_task *task)
{
    /* market_id, limit[, interval[, version]] */

    /* market_id */
    task->market = get_market(params, 0);
    if (task->market == NULL)
        return ERR_INVALID_ARGUMENT;

    /* limit: the levels of a side, 1 to ME_DEPTH_LIMIT_MAX */
    if (get_uint32(params, 1, &task->depth.limit) < 0)
        return ERR_INVALID_ARGUMENT;
    if (task->depth.limit == 0 || task->depth.limit > ME_DEPTH_LIMIT_MAX)
        return ERR_INVALID_ARGUMENT;

    /* interval: optional, the step of prices to merge into, >= 0; 0 for none */
    dec_make(&task->depth.interval, 0, task->market->price_prec);
    if (has_param(params, 2)) {
        if (get_dec(params, 2, task->market->price_prec, &task->depth.interval) < 0)
            return ERR_INVALID_ARGUMENT;
        if (dec_sign(task->depth.interval) < 0)
            return ERR_INVALID_ARGUMENT;
    }

    /* version: optional, the one the asker has */
    if (has_param(params, 3)) {
        if (json_arr_get_uint(params, 3, &task->depth.version) < 0)
            return ERR_INVALID_ARGUMENT;
        task->depth.has_version = true;
    }
    return 0;
}

static int check_pending(const json_val *params, me_task *task)
{
    /* user_id, market_id, offset, limit */

    /* user_id */
    if (get_uint32(params, 0, &task->user_id) < 0)
        return ERR_INVALID_ARGUMENT;

    /* market_id: 0 for every market */
    uint32_t market_id;
    if (get_uint32(params, 1, &market_id) < 0)
        return ERR_INVALID_ARGUMENT;
    if (market_id == 0) {
        task->market = NULL;
    } else {
        task->market = market_get_id(market_id);
        if (task->market == NULL)
            return ERR_INVALID_ARGUMENT;
    }

    /* offset: the orders to skip, newest first */
    if (json_arr_get_uint(params, 2, &task->pending.offset) < 0)
        return ERR_INVALID_ARGUMENT;

    /* limit: 1 to ME_PENDING_LIMIT_MAX */
    if (get_uint32(params, 3, &task->pending.limit) < 0)
        return ERR_INVALID_ARGUMENT;
    if (task->pending.limit == 0 || task->pending.limit > ME_PENDING_LIMIT_MAX)
        return ERR_INVALID_ARGUMENT;
    return 0;
}

static int check_book(const json_val *params, me_task *task)
{
    /* market_id, side, limit[, price[, order_id]] */

    /* market_id */
    task->market = get_market(params, 0);
    if (task->market == NULL)
        return ERR_INVALID_ARGUMENT;

    /* side: 1 ask, 2 bid */
    if (get_uint32(params, 1, &task->book.side) < 0)
        return ERR_INVALID_ARGUMENT;
    if (task->book.side != MARKET_ORDER_SIDE_ASK && task->book.side != MARKET_ORDER_SIDE_BID)
        return ERR_INVALID_ARGUMENT;

    /* limit: 1 to ME_BOOK_LIMIT_MAX */
    if (get_uint32(params, 2, &task->book.limit) < 0)
        return ERR_INVALID_ARGUMENT;
    if (task->book.limit == 0 || task->book.limit > ME_BOOK_LIMIT_MAX)
        return ERR_INVALID_ARGUMENT;

    /* price: optional, the orders from it on, > 0 */
    if (has_param(params, 3)) {
        if (get_dec(params, 3, task->market->price_prec, &task->book.price) < 0)
            return ERR_INVALID_ARGUMENT;
        if (dec_sign(task->book.price) <= 0)
            return ERR_INVALID_ARGUMENT;
        task->book.has_start = true;
    }

    /* order_id: optional, with a price: of that price those after this order */
    if (has_param(params, 4)) {
        if (!task->book.has_start)
            return ERR_INVALID_ARGUMENT;
        if (json_arr_get_uint(params, 4, &task->book.order_id) < 0)
            return ERR_INVALID_ARGUMENT;
    }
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
static void reply_asset_list(const me_task *task)
{
    json_writer *json = reply_begin();
    json_begin_arr(json);
    for (size_t i = 0; i < asset_count(); i++) {
        const asset_t *a = asset_at(i);
        json_begin_obj(json);
        json_add_str(json, "name", a->name);
        json_add_uint(json, "id", a->id);
        json_add_int(json, "prec", a->prec);
        json_end_obj(json);
    }
    json_end_arr(json);
    reply_end(task, json);
}

static void reply_market_list(const me_task *task)
{
    json_writer *json = reply_begin();
    json_begin_arr(json);
    for (size_t i = 0; i < market_count(); i++) {
        const market_t *market = market_at(i);
        json_begin_obj(json);
        json_add_uint(json, "id", market->id);
        json_add_str(json, "name", market->name);
        json_add_uint(json, "stock_id", market->stock->id);
        json_add_str(json, "stock", market->stock->name);
        json_add_uint(json, "money_id", market->money->id);
        json_add_str(json, "money", market->money->name);
        json_add_int(json, "stock_prec", market->stock->prec);
        json_add_int(json, "money_prec", market->money->prec);
        json_add_int(json, "price_prec", market->price_prec);
        json_add_int(json, "amount_prec", market->amount_prec);
        json_add_str(json, "min_amount", dec_str(market->min_amount, false));
        json_add_arr(json, "depth_steps");
        for (int j = 0; j < market->depth_step_count; j++)
            json_put_str(json, dec_str(market->depth_steps[j], true));
        json_end_arr(json);
        json_end_obj(json);
    }
    json_end_arr(json);
    reply_end(task, json);
}

static void handle_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->pkg_type != RPC_PKG_TYPE_REQUEST)
        return;

    char buf[sizeof(me_task) + ME_TASK_TAIL_MAX];
    me_task *task = (me_task *)buf;
    memset(task, 0, sizeof(me_task));
    task->type = TASK_REQUEST;
    task->command = pkg->command;
    task->ses_id = ses->id;
    task->sequence = pkg->sequence;
    task->req_id = pkg->req_id;

    log_trace("request: connection %"PRIu64", command %u, sequence %u, req_id %"PRIu64": %.*s", ses->id,
            pkg->command, pkg->sequence, pkg->req_id, (int)(pkg->body_size > 512 ? 512 : pkg->body_size),
            pkg->body ? (const char *)pkg->body : "");

    if (__atomic_load_n(&stopping, __ATOMIC_SEQ_CST)) {
        log_debug("request: command %u refused: stopping", pkg->command);
        reply_error(task, ERR_SERVICE_UNAVAILABLE);
        return;
    }

    json_err err;
    json_val *params = json_parse(pkg->body ? pkg->body : "", pkg->body_size, 0, &err);
    if (params == NULL || !json_is_arr(params)) {
        log_debug("request: command %u from connection %"PRIu64": the body is not a JSON array (line %zu, column %zu)",
                pkg->command, ses->id, err.line, err.col);
        json_free(params);
        reply_error(task, ERR_INVALID_ARGUMENT);
        return;
    }

    int ret = 0;
    bool write = false;     /* a change, to a writer (see below); else to a reader */
    switch (pkg->command) {
    case CMD_ASSET_LIST:
        reply_asset_list(task);
        goto out;
    case CMD_MARKET_LIST:
        reply_market_list(task);
        goto out;
    case CMD_ASSET_QUERY:
        ret = check_asset_query(params, task);
        break;
    case CMD_ASSET_UPDATE:
        ret = check_asset_update(params, task);
        write = true;
        break;
    case CMD_ORDER_PUT_LIMIT:
        ret = check_put_limit(params, task);
        write = true;
        break;
    case CMD_ORDER_PUT_MARKET:
        ret = check_put_market(params, task);
        write = true;
        break;
    case CMD_ORDER_CANCEL:
        ret = check_cancel(params, task);
        write = true;
        break;
    case CMD_DEPTH_QUERY:
        ret = check_depth(params, task);
        break;
    case CMD_ORDER_BOOK:
        ret = check_book(params, task);
        break;
    case CMD_ORDER_PENDING:
        ret = check_pending(params, task);
        break;
    case CMD_ORDER_PENDING_DETAIL:
        ret = check_pending_detail(params, task);
        break;
    case CMD_MARKET_STATUS:
        ret = check_market_status(params, task);
        break;
    default:
        ret = ERR_METHOD_NOT_FOUND;
        break;
    }

    if (ret != 0) {
        log_debug("request: command %u from connection %"PRIu64" refused: %s", pkg->command, ses->id,
                reply_error_text(ret));
        reply_error(task, ret);
        goto out;
    }
    if (write && binlog_broken()) {
        /* a change that could not be written: lost on a restart */
        log_debug("request: command %u refused: the binlog is broken", pkg->command);
        reply_error(task, ERR_SERVICE_UNAVAILABLE);
        goto out;
    }
    if (write && message_broken()) {
        /* a message of the output is missing in its place: no more */
        log_debug("request: command %u refused: the output to Kafka is broken", pkg->command);
        reply_error(task, ERR_SERVICE_UNAVAILABLE);
        goto out;
    }
    if (write && __atomic_load_n(&refusing, __ATOMIC_RELAXED)) {
        /* the binlog or the output is behind: try again a moment later */
        __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
        log_debug("request: command %u refused: busy, the binlog or the output is behind", pkg->command);
        reply_error(task, ERR_SERVICE_BUSY);
        goto out;
    }
    size_t size = sizeof(me_task) + task->tail_len;
    int posted;
    if (write && task->command == CMD_ASSET_UPDATE)
        posted = writer_post_user(task->user_id, task, size);
    else if (write)
        posted = writer_post_market(task->market, task, size);    /* an order: the writer of its market */
    else
        posted = reader_post(task, size);
    if (posted < 0) {
        log_debug("request: command %u refused: busy, the queue of its thread is full", pkg->command);
        reply_error(task, ERR_SERVICE_BUSY);
    }

out:
    json_free(params);
}

static void on_recv_pkg(nw_ses *ses, rpc_pkg *pkg)
{
    __atomic_add_fetch(&in_hand, 1, __ATOMIC_SEQ_CST);
    handle_pkg(ses, pkg);
    __atomic_sub_fetch(&in_hand, 1, __ATOMIC_SEQ_CST);
}

static void on_open(nw_ses *ses)
{
    char addr[NW_SOCK_HUMAN_ADDR_SIZE];
    log_info("rpc: connection %"PRIu64" from %s", ses->id, nw_sock_human_addr_s(&ses->peer_addr, addr));
}

static void on_close(nw_ses *ses)
{
    char addr[NW_SOCK_HUMAN_ADDR_SIZE];
    log_info("rpc: connection %"PRIu64" from %s closed", ses->id, nw_sock_human_addr_s(&ses->peer_addr, addr));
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
    type.on_open = on_open;
    type.on_close = on_close;
    type.on_error_msg = on_error_msg;
    type.on_hub_send = on_hub_send;
    type.on_thread_stop = on_io_thread_stop;
    svr = rpc_svr_create(&settings.svr, &type, NULL);
    if (svr == NULL)
        return -1;
    return rpc_svr_start(svr);
}

void server_refuse_changes(bool refuse, const char *why)
{
    bool was = __atomic_exchange_n(&refusing, refuse, __ATOMIC_RELAXED);
    if (refuse && !was)
        log_warn("changes are refused (busy): %s", why);
    if (!refuse && was)
        log_warn("changes are taken again");
}

uint64_t server_changes_refused(void)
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
