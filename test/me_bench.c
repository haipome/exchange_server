/*
 * Load test of matchengine, on asnw.
 *
 *     me_bench [options]
 *
 *     -h, --host HOST          server (127.0.0.1)
 *     -p, --port PORT          rpc port (7316)
 *     -c, --connections N      connections (4)
 *     -t, --threads N          threads the connections are spread on (as
 *                              many as connections, at most 4)
 *     -s, --seconds S          seconds counted (10)
 *     -W, --warmup S           seconds before counting (2 with --depth, else 0)
 *     -w, --window N           requests in flight on a connection (100); with
 *                              --rate, the most a connection has in flight
 *     -r, --rate N             requests a second in all, at a fixed rate (0:
 *                              no rate, every connection keeps --window
 *                              requests in flight)
 *     -u, --users N            users, funded first (10000)
 *     -U, --split-users        each market has users of its own: the users
 *                              are split evenly over the markets (off: any
 *                              user trades on any market)
 *     -x, --cross PCT          percent of the orders that cross the book; -1
 *                              (default): prices around the middle, about
 *                              half of the orders trade
 *     -m, --markets N          markets the orders go to (1)
 *     -d, --depth N            resting orders to keep on each side of a
 *                              market, with cancels (0: never cancel)
 *     -D, --depth-other N      the same for the markets but the first (--depth)
 *     -H, --hot PCT[,PCT...]   percent of the orders on the first market, the
 *                              second ..., the rest even on the others (-1:
 *                              all even)
 *     -Z, --zipf S             orders spread on the markets by Zipf's law:
 *                              market k (from 0) has a share as 1 / (k + 1)^S,
 *                              and keeps a depth from --depth (the first) down
 *                              toward --depth-other by the same weight (0: off;
 *                              --hot is then not used)
 *     -S, --sweep N            orders that cross are N times bigger: each
 *                              takes about N resting orders (1)
 *     -P, --prices FILE        use the markets of FILE, not the four below:
 *                              [{"name": "BTCUSDT", "price": "45000"}, ...],
 *                              all of them, or the first --markets
 *     -C, --checksum           send packets with a checksum (off: the server
 *                              then does not check them; replies with one
 *                              are checked)
 *
 * The first four markets are BTCUSDT, ETHUSDT, BCHUSDT, LTCUSDT; past them,
 * copies of these four named BTCUSDT4, ETHUSDT5 ..., which the server must
 * have configured with the parameters of the one they copy. Requests name
 * markets and assets by id: the ids of these names are asked for first,
 * with market.list and asset.list.
 *
 * With --prices, the markets are those of a file, with the middle price of
 * each; their decimals come from market.list, and the amount of an order is
 * 10 to 100 times the min_amount. Every user is given all of the assets of
 * these markets.
 *
 * With --depth, each connection keeps its share of the resting orders of a
 * side: once it has more, it cancels one of its own, picked at random, in
 * place of its next order.
 *
 * Each thread runs an asnw loop with its connections; what a turn of the
 * loop makes is sent at the end of the turn, in one write a connection.
 * The requests go out in one of two ways:
 *
 * - Closed loop (the default): every connection keeps --window requests in
 *   flight, a reply makes the next request. It finds the most the server
 *   does, but the latency is then the time in the queue: the requests in
 *   flight over the rate.
 * - Fixed rate (--rate): the requests are due one after the other, at the
 *   rate, each thread its share; one that is due goes out on a connection
 *   of the thread with less than --window in flight. Its latency counts
 *   from when it was due, so that a wait in the client counts too (when
 *   every connection is full, or the thread is late): the latency of the
 *   server at a load, not of the queue the client makes. A timerfd wakes
 *   the loop when the next request is due: a sleep of epoll alone can be
 *   late by 1 ms, and spinning takes the cores of the server.
 */

# define _GNU_SOURCE

# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdint.h>
# include <stdbool.h>
# include <math.h>
# include <time.h>
# include <getopt.h>
# include <pthread.h>
# include <unistd.h>
# include <errno.h>
# include <sys/timerfd.h>

# include "nw_loop.h"
# include "nw_timer.h"
# include "nw_sock.h"
# include "ut_rpc_clt.h"
# include "ut_json.h"
# include "ut_config.h"

/* command numbers and error codes, see utils/ut_define.h */
# define CMD_ASSET_LIST         101
# define CMD_ASSET_UPDATE       104
# define CMD_ORDER_PUT_LIMIT    201
# define CMD_ORDER_CANCEL       203
# define CMD_MARKET_LIST        301
# define CMD_MARKET_STATUS      303
# define ERR_BALANCE_NOT_ENOUGH 10
# define ERR_ORDER_NOT_FOUND    12

# define FUND_WINDOW            1000    /* deposits in flight */
# define MARKETS_MAX            4096
# define HOT_MAX                16      /* percents of --hot */
# define BAND_MIN               10      /* with --prices: prices on a side of the middle, at least */
# define FUND_MIN_AMOUNTS       1000000 /* with --prices: what a user is given of a stock, in min_amounts */

/*
 * Options.
 */

typedef struct bench_opts {
    const char *host;
    int         port;
    int         connections;
    int         threads;
    double      seconds;
    double      warmup;
    int         window;
    double      rate;
    int         users;
    bool        split_users;
    int         cross;
    int         markets;
    int         depth;
    int         depth_other;
    double      hot[HOT_MAX];   /* percents of the first markets */
    int         hot_count;      /* 0: all even */
    double      zipf;
    int         sweep;
    const char *prices;
    bool        checksum;
} bench_opts;

/*
 * Markets.
 */

typedef struct bench_market {
    uint32_t id;            /* from market.list */
    char     name[32];
    double   price;         /* with --prices: the middle price, from the file */
    int      price_prec;
    unsigned mid;           /* the middle price, in units of price_prec decimals */
    unsigned band;          /* how far from the middle the orders go, in the same units */
    int      prec;          /* decimals of the amount */
    unsigned amin;          /* the range of the amount, in units of prec decimals */
    unsigned amax;
    int      depth;         /* resting orders kept on a side, of all connections */
    double   share_end;     /* with --zipf or --hot: the share of the markets up to this one */
} bench_market;

/* a coin that every user is given at the start */
typedef struct bench_coin {
    uint32_t id;
    char     name[32];
    char     amount[32];
} bench_coin;

/*
 * Statistics, one per thread, added up at the end. The latency is kept in
 * a histogram of 64 buckets for each power of two of nanoseconds, about
 * 1% wide: what it takes does not grow with the requests.
 */

enum { REQ_PUT = 0, REQ_CANCEL, REQ_KINDS };

# define HIST_SUB       64
# define HIST_BUCKETS   (40 * HIST_SUB)
# define CODE_MAX       32

typedef struct histogram {
    uint64_t count[HIST_BUCKETS];
    uint64_t total;
    double   sum;
    double   max;
} histogram;

typedef struct stats {
    uint64_t  done[REQ_KINDS];
    uint64_t  cancel_gone;                  /* cancels of orders that were filled already */
    uint64_t  codes[REQ_KINDS][CODE_MAX];   /* errors by code, the last for any above */
    uint64_t  lost;                         /* replies to requests the ring no longer holds */
    histogram latency;
} stats;

/*
 * A connection of the test, and the thread it is on.
 */

typedef struct inflight {
    double   sent;
    uint32_t seq;
    uint32_t kind;          /* REQ_ */
    uint32_t market;
    uint32_t side;          /* 1 ask, 2 bid */
    uint32_t user;
} inflight;

typedef struct resting {
    uint64_t id;
    uint32_t user;
} resting;

/* the resting orders a connection has on a side of a market */
typedef struct resting_list {
    resting *items;
    size_t   count;
    size_t   cap;
} resting_list;

typedef struct worker worker;

typedef struct conn {
    worker       *w;
    rpc_clt      *clt;
    uint64_t      seed;
    uint32_t      seq;
    inflight     *ring;         /* the requests in flight, by sequence */
    size_t        ring_size;
    resting_list *books;        /* markets * 2, by market then side */
    bool          connected;
    int           in_flight;
    char         *out;          /* requests made in this turn of the loop */
    size_t        out_len;
    size_t        out_cap;
    bool          dirty;
    struct conn  *next_dirty;
} conn;

struct worker {
    int         index;
    pthread_t   thread;
    conn       *conns;
    int         nconns;
    conn       *dirty;          /* the connections with something to send */
    ev_prepare  prepare;
    nw_timer    tick;
    stats       st;

    /* with --rate */
    int         connected;      /* connections that are up: the requests are due once all are */
    bool        scheduled;
    double      next_due;       /* when the next request is due */
    double      interval;       /* between two requests of this thread */
    int         next_conn;      /* where the search for a connection with room starts */
    int         due_fd;         /* a timerfd that wakes the loop when the next request is due */
    ev_io       due_io;
    double      armed_at;       /* when due_fd fires, 0 if it does not */
};

/* the client of the main thread: the phase it is in, and its requests */
enum { PHASE_IDS = 1, PHASE_FUND, PHASE_STATUS };

typedef struct control {
    rpc_clt *clt;
    int      phase;
    uint32_t sent;
    uint32_t done;
    uint32_t total;
    uint32_t errors;
    uint64_t business;
    uint64_t resting;
} control;

/*
 * The state of the test.
 */

static bench_opts opts = {
    .host = "127.0.0.1", .port = 7316, .connections = 4, .threads = 0, .seconds = 10, .warmup = -1,
    .window = 100, .users = 10000, .cross = -1, .markets = 0, .depth = 0, .depth_other = -1,
    .sweep = 1,
};

/* the markets without --prices; the depth and the share are set by make_markets */
static const bench_market templates[] = {
    /* 0.001 .. 0.01 BTC at 50000 */
    { .name = "BTCUSDT", .price_prec = 2, .mid = 5000000, .band = 5000, .prec = 6, .amin = 1000, .amax = 9999 },
    /* 0.01 .. 0.1 ETH at 3000 */
    { .name = "ETHUSDT", .price_prec = 2, .mid = 300000, .band = 300, .prec = 5, .amin = 1000, .amax = 9999 },
    /* 0.1 .. 1 BCH at 400 */
    { .name = "BCHUSDT", .price_prec = 2, .mid = 40000, .band = 40, .prec = 4, .amin = 1000, .amax = 9999 },
    /* 0.5 .. 5 LTC at 80 */
    { .name = "LTCUSDT", .price_prec = 2, .mid = 8000, .band = 8, .prec = 3, .amin = 500, .amax = 5000 },
};
static bench_market *markets;

static int    stop_flag;
static int    failed;
static double measure_from;     /* replies are counted between the two */
static double measure_to;

static control ctl;

/* what each user is given without --prices */
static const bench_coin coin_templates[] = {
    { 0, "USDT", "100000000" },
    { 0, "BTC", "10000" },
    { 0, "ETH", "100000" },
    { 0, "BCH", "1000000" },
    { 0, "LTC", "1000000" },
};
static bench_coin *coins;               /* the ids are from asset.list, or market.list */
static uint32_t    coin_count;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int hist_index(double seconds)
{
    double ns = seconds * 1e9;
    if (ns < 1)
        return 0;
    int i = (int)(log2(ns) * HIST_SUB);
    return i < HIST_BUCKETS ? i : HIST_BUCKETS - 1;
}

/* the top of a bucket, in seconds */
static double hist_value(int index)
{
    return exp2((double)(index + 1) / HIST_SUB) * 1e-9;
}

static void hist_add(histogram *h, double seconds)
{
    h->count[hist_index(seconds)]++;
    h->total++;
    h->sum += seconds;
    if (seconds > h->max)
        h->max = seconds;
}

static void hist_merge(histogram *to, const histogram *from)
{
    for (int i = 0; i < HIST_BUCKETS; i++)
        to->count[i] += from->count[i];
    to->total += from->total;
    to->sum += from->sum;
    if (from->max > to->max)
        to->max = from->max;
}

static double hist_percentile(const histogram *h, double p)
{
    uint64_t want = (uint64_t)((double)h->total * p);
    uint64_t seen = 0;
    for (int i = 0; i < HIST_BUCKETS; i++) {
        seen += h->count[i];
        if (seen > want)
            return hist_value(i) < h->max ? hist_value(i) : h->max;
    }
    return h->max;
}

static void fail(const char *what)
{
    fprintf(stderr, "me_bench: %s\n", what);
    __atomic_store_n(&failed, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&stop_flag, 1, __ATOMIC_RELAXED);
}

static bool stopping(void)
{
    return __atomic_load_n(&stop_flag, __ATOMIC_RELAXED);
}

static uint32_t rnd(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return (uint32_t)(*s >> 32);
}

/*
 * What to ask next.
 */

/* with --zipf or --hot: the first market whose share_end is past a random point */
static uint32_t pick_by_share(uint64_t *seed)
{
    double point = (double)rnd(seed) / 4294967296.0;
    uint32_t lo = 0;
    uint32_t hi = (uint32_t)opts.markets - 1;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (markets[mid].share_end > point)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

static uint32_t pick_market(uint64_t *seed)
{
    if (opts.zipf > 0 || opts.hot_count > 0)
        return pick_by_share(seed);
    return rnd(seed) % (uint32_t)opts.markets;
}

/* the resting orders a connection keeps on a side of a market */
static size_t share_of(uint32_t market)
{
    size_t depth = (size_t)markets[market].depth;
    return (depth + (size_t)opts.connections - 1) / (size_t)opts.connections;
}

static resting_list *book_of(conn *c, uint32_t market, uint32_t side)
{
    return &c->books[market * 2 + (side - 1)];
}

/* the price of an order, in units of price_prec decimals */
static unsigned order_price(const bench_market *m, uint32_t side, uint64_t *seed, bool *crossing)
{
    unsigned band = m->band;
    *crossing = false;
    if (opts.cross < 0)
        return m->mid - band + rnd(seed) % (2 * band + 1);     /* around the middle */
    if (rnd(seed) % 10000 < (unsigned)opts.cross * 100) {
        *crossing = true;               /* takes the best of the other side */
        return side == 1 ? m->mid - 2 * band : m->mid + 2 * band;
    }
    unsigned off = 1 + rnd(seed) % band;                      /* away from the middle */
    return side == 1 ? m->mid + off : m->mid - off;
}

/*
 * The bodies of the requests are written by hand: snprintf took half of
 * the time of the test.
 */

static char *put_str(char *p, const char *s)
{
    size_t n = strlen(s);
    memcpy(p, s, n);
    return p + n;
}

static char *put_uint(char *p, uint64_t v)
{
    char tmp[20];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        *p++ = tmp[--n];
    return p;
}

/* v / 10^prec with prec decimals */
static char *put_fixed(char *p, uint64_t v, int prec)
{
    uint64_t scale = 1;
    for (int i = 0; i < prec; i++)
        scale *= 10;
    p = put_uint(p, v / scale);
    if (prec == 0)
        return p;
    *p++ = '.';
    uint64_t frac = v % scale;
    for (int i = prec - 1; i >= 0; i--) {
        p[i] = (char)('0' + frac % 10);
        frac /= 10;
    }
    return p + prec;
}

/* [user, market id, side, "amount", "price", "bench"] */
static void body_put(char *body, const inflight *f, uint64_t *seed)
{
    const bench_market *m = &markets[f->market];
    bool crossing;
    unsigned price = order_price(m, f->side, seed, &crossing);
    uint64_t amount = m->amin + rnd(seed) % (m->amax - m->amin + 1);
    if (crossing)
        amount *= (uint64_t)opts.sweep;
    char *p = body;
    *p++ = '[';
    p = put_uint(p, f->user);
    *p++ = ',';
    p = put_uint(p, m->id);
    *p++ = ',';
    p = put_uint(p, f->side);
    p = put_str(p, ",\"");
    p = put_fixed(p, amount, m->prec);
    p = put_str(p, "\",\"");
    p = put_fixed(p, price, m->price_prec);
    p = put_str(p, "\",\"bench\"]");
    *p = '\0';
}

/* [user, market id, order_id], with one of the resting orders of the
 * connection, which is taken off its list */
static void body_cancel(char *body, inflight *f, resting_list *book, uint64_t *seed)
{
    size_t k = rnd(seed) % book->count;
    resting o = book->items[k];
    book->items[k] = book->items[--book->count];
    f->user = o.user;
    char *p = body;
    *p++ = '[';
    p = put_uint(p, o.user);
    *p++ = ',';
    p = put_uint(p, markets[f->market].id);
    *p++ = ',';
    p = put_uint(p, o.id);
    *p++ = ']';
    *p = '\0';
}

static void out_append(conn *c, const void *data, size_t len)
{
    if (c->out_len + len > c->out_cap) {
        size_t cap = c->out_cap ? c->out_cap * 2 : 64 << 10;
        while (cap < c->out_len + len)
            cap *= 2;
        char *more = realloc(c->out, cap);
        if (more == NULL) {
            fail("out of memory");
            return;
        }
        c->out = more;
        c->out_cap = cap;
    }
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
    if (!c->dirty) {
        c->dirty = true;
        c->next_dirty = c->w->dirty;
        c->w->dirty = c;
    }
}

static void queue_pkg(conn *c, uint32_t command, uint32_t seq, const char *body)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = command;
    pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
    pkg.sequence = seq;
    pkg.req_id = seq;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)strlen(body);
    uint32_t size;
    void *data = rpc_pack(&pkg, &size);
    if (data == NULL) {
        fail("rpc_pack failed");
        return;
    }
    out_append(c, data, size);
}

static uint32_t pick_user(uint64_t *seed, uint32_t market)
{
    if (!opts.split_users)
        return 1 + rnd(seed) % (uint32_t)opts.users;
    uint32_t group = (uint32_t)(opts.users / opts.markets);
    return 1 + market * group + rnd(seed) % group;
}

static void next_request(conn *c, double t)
{
    c->seq++;
    c->in_flight++;
    inflight *f = &c->ring[c->seq % c->ring_size];
    f->sent = t;
    f->seq = c->seq;
    f->market = pick_market(&c->seed);
    f->side = 1 + (rnd(&c->seed) & 1);
    f->user = pick_user(&c->seed, f->market);

    resting_list *book = book_of(c, f->market, f->side);
    f->kind = opts.depth && book->count > share_of(f->market) ? REQ_CANCEL : REQ_PUT;

    char body[256];
    switch (f->kind) {
    case REQ_PUT:
        body_put(body, f, &c->seed);
        queue_pkg(c, CMD_ORDER_PUT_LIMIT, f->seq, body);
        break;
    case REQ_CANCEL:
        body_cancel(body, f, book, &c->seed);
        queue_pkg(c, CMD_ORDER_CANCEL, f->seq, body);
        break;
    default:
        break;
    }
}

/*
 * Replies.
 */

/* the order id and whether it rests, from the result of an order:
 * {"error":null,"result":{"id":N, ... "left":"X", ...}, ...}. one pass,
 * left rests if it has a digit that is not 0 */
static int parse_order(const char *body, size_t len, uint64_t *id, bool *rests)
{
    const char *end = body + len;
    const char *p = memmem(body, len, "\"id\":", 5);
    if (p == NULL)
        return -1;
    uint64_t v = 0;
    for (p += 5; p < end && *p >= '0' && *p <= '9'; p++)
        v = v * 10 + (uint64_t)(*p - '0');
    *id = v;
    if ((p = memmem(p, (size_t)(end - p), "\"left\":\"", 8)) == NULL)
        return -1;
    *rests = false;
    for (p += 8; p < end && *p != '"'; p++)
        if (*p >= '1' && *p <= '9') {
            *rests = true;
            break;
        }
    return 0;
}

static void on_put_reply(conn *c, const inflight *f, const rpc_pkg *pkg)
{
    if (pkg->result != 0 || opts.depth == 0)
        return;
    uint64_t id;
    bool rests;
    if (parse_order(pkg->body, pkg->body_size, &id, &rests) < 0 || !rests)
        return;
    resting_list *book = book_of(c, f->market, f->side);
    if (book->count == book->cap) {
        size_t cap = book->cap ? book->cap * 2 : 1024;
        resting *more = realloc(book->items, cap * sizeof(resting));
        if (more == NULL) {
            fail("out of memory");
            return;
        }
        book->items = more;
        book->cap = cap;
    }
    book->items[book->count++] = (resting){ id, f->user };
}

static void count_reply(stats *st, const inflight *f, int error, double t)
{
    if (t < measure_from || t > measure_to)
        return;
    st->done[f->kind]++;
    if (f->kind == REQ_CANCEL && error == ERR_ORDER_NOT_FOUND)
        st->cancel_gone++;
    else if (error)
        st->codes[f->kind][error < CODE_MAX - 1 ? error : CODE_MAX - 1]++;
    hist_add(&st->latency, t - f->sent);
}

static void on_test_reply(nw_ses *ses, rpc_pkg *pkg)
{
    conn *c = rpc_clt_of(ses)->privdata;
    if (stopping())
        return;
    double t = now();
    const inflight *f = &c->ring[pkg->sequence % c->ring_size];
    if (f->seq != pkg->sequence) {
        c->w->st.lost++;
    } else {
        switch (f->kind) {
        case REQ_PUT:
            on_put_reply(c, f, pkg);
            break;
        case REQ_CANCEL:
            break;      /* off the list since it was sent */
        default:
            break;
        }
        count_reply(&c->w->st, f, (int)pkg->result, t);
    }
    c->in_flight--;
    if (opts.rate == 0)
        next_request(c, t);     /* closed loop; with --rate, on_prepare sends what is due */
}

static void on_test_connect(nw_ses *ses, bool result)
{
    conn *c = rpc_clt_of(ses)->privdata;
    if (!result) {
        fail("can't connect");
        return;
    }
    c->connected = true;
    worker *w = c->w;
    w->connected++;
    if (opts.rate > 0) {
        /* the requests are due from when the last connection is up */
        if (w->connected == w->nconns) {
            w->next_due = now();
            w->scheduled = true;
        }
        return;
    }
    double t = now();
    for (int i = 0; i < opts.window; i++)
        next_request(c, t);
}

static void on_test_close(nw_ses *ses)
{
    if (!stopping())
        fail("a connection was lost");
}

static void on_error_msg(nw_ses *ses, const char *msg)
{
    fprintf(stderr, "me_bench: %s\n", msg);
}

/*
 * The threads of the test.
 */

/*
 * With --rate.
 */

/* a connection of the thread with room for one more request, from
 * next_conn on, so that they take turns; NULL if all are full */
static conn *conn_with_room(worker *w)
{
    for (int k = 0; k < w->nconns; k++) {
        int i = (w->next_conn + k) % w->nconns;
        conn *c = &w->conns[i];
        if (!c->connected)
            continue;
        if (c->in_flight >= opts.window)
            continue;
        w->next_conn = (i + 1) % w->nconns;
        return c;
    }
    return NULL;
}

/* every request that is due goes out, timed from when it was due; if all
 * connections are full, the rest waits for replies, and the wait counts */
static void send_due(worker *w, double t)
{
    while (w->next_due <= t) {
        conn *c = conn_with_room(w);
        if (c == NULL)
            return;
        next_request(c, w->next_due);
        w->next_due += w->interval;
    }
}

/* due_fd fired: on_prepare sends what is due */
static void on_due(struct ev_loop *loop, ev_io *watcher, int events)
{
    worker *w = watcher->data;
    uint64_t expirations;
    ssize_t n = read(w->due_fd, &expirations, sizeof(expirations));
    if (n < 0 && errno != EAGAIN)
        fail("read of the timerfd failed");
    w->armed_at = 0;
}

/* due_fd fires at time t (of now(), CLOCK_MONOTONIC), or never if t is 0 */
static void arm_due(worker *w, double t)
{
    if (w->armed_at == t)
        return;
    struct itimerspec spec;
    memset(&spec, 0, sizeof(spec));
    if (t > 0) {
        spec.it_value.tv_sec = (time_t)t;
        spec.it_value.tv_nsec = (long)((t - (double)spec.it_value.tv_sec) * 1e9);
    }
    if (timerfd_settime(w->due_fd, TFD_TIMER_ABSTIME, &spec, NULL) < 0) {
        fail("timerfd_settime failed");
        return;
    }
    w->armed_at = t;
}

/* how the loop waits for the next request: if it is due already, all
 * connections are full, and replies wake the loop; else due_fd does */
static void wait_for_due(worker *w, double t)
{
    if (w->next_due <= t) {
        arm_due(w, 0);
        return;
    }
    arm_due(w, w->next_due);
}

/*
 * The loop of a thread.
 */

/* what the replies of this turn made goes out */
static void flush_out(worker *w)
{
    while (w->dirty) {
        conn *c = w->dirty;
        w->dirty = c->next_dirty;
        c->dirty = false;
        if (c->out_len && rpc_clt_connected(c->clt) &&
                nw_ses_send(&c->clt->raw_clt->ses, c->out, c->out_len) < 0 && !stopping())
            fail("can't send");
        c->out_len = 0;
    }
}

/* the loop is about to wait: with --rate, the requests that are due are
 * made; then what this turn made goes out */
static void on_prepare(struct ev_loop *loop, ev_prepare *watcher, int events)
{
    worker *w = watcher->data;
    if (w->scheduled && !stopping()) {
        send_due(w, now());
        wait_for_due(w, now());
    }
    flush_out(w);
}

static void on_tick(nw_timer *timer, void *privdata)
{
    if (stopping())
        nw_loop_break();
}

static rpc_clt *make_client(const char *name, rpc_clt_type *type, void *privdata)
{
    char addr[300];
    snprintf(addr, sizeof(addr), "tcp@%s:%d", opts.host, opts.port);
    nw_addr a;
    int sock_type;
    if (nw_sock_addr_parse(addr, &a, &sock_type) < 0)
        return NULL;
    rpc_clt_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.name = (char *)name;
    cfg.addr_count = 1;
    cfg.addrs = &a;
    cfg.sock_type = sock_type;
    cfg.max_pkg_size = 1 << 20;
    cfg.heartbeat_timeout = 30;
    return rpc_clt_create(&cfg, type, privdata);
}

static int conn_init(conn *c, worker *w, int i, rpc_clt_type *type)
{
    c->w = w;
    c->seed = 0x9E3779B97F4A7C15ULL * (uint64_t)(w->index * 1000 + i + 1);
    c->ring_size = (size_t)opts.window * 64;
    c->ring = calloc(c->ring_size, sizeof(inflight));
    c->books = calloc((size_t)opts.markets * 2, sizeof(resting_list));
    c->clt = make_client("matchengine", type, c);
    if (c->ring == NULL || c->books == NULL || c->clt == NULL)
        return -1;
    return rpc_clt_start(c->clt);
}

static void conn_release(conn *c)
{
    if (c->clt)
        rpc_clt_release(c->clt);
    for (int k = 0; c->books && k < opts.markets * 2; k++)
        free(c->books[k].items);
    free(c->books);
    free(c->ring);
    free(c->out);
}

static void *worker_main(void *arg)
{
    worker *w = arg;
    rpc_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_test_reply;
    type.on_connect = on_test_connect;
    type.on_close = on_test_close;
    type.on_error_msg = on_error_msg;

    for (int i = 0; i < w->nconns; i++)
        if (conn_init(&w->conns[i], w, i, &type) < 0) {
            fail("can't make a connection");
            break;
        }
    w->due_fd = -1;
    if (opts.rate > 0) {
        w->interval = (double)opts.connections / (opts.rate * (double)w->nconns);
        w->due_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (w->due_fd < 0) {
            fail("timerfd_create failed");
        } else {
            ev_io_init(&w->due_io, on_due, w->due_fd, EV_READ);
            w->due_io.data = w;
            ev_io_start(nw_default_loop, &w->due_io);
        }
    }
    ev_prepare_init(&w->prepare, on_prepare);
    w->prepare.data = w;
    ev_prepare_start(nw_default_loop, &w->prepare);
    nw_timer_set(&w->tick, 0.01, true, on_tick, w);
    nw_timer_start(&w->tick);

    nw_loop_run();

    nw_timer_stop(&w->tick);
    if (w->due_fd >= 0) {
        ev_io_stop(nw_default_loop, &w->due_io);
        close(w->due_fd);
    }
    ev_prepare_stop(nw_default_loop, &w->prepare);
    for (int i = 0; i < w->nconns; i++)
        conn_release(&w->conns[i]);
    nw_loop_release();
    return NULL;
}

/*
 * The main thread: funds the users, waits for the test, then asks for the
 * books, with a client of its own.
 */

static void send_control(uint32_t command, const char *body)
{
    rpc_pkg pkg;
    memset(&pkg, 0, sizeof(pkg));
    pkg.command = command;
    pkg.pkg_type = RPC_PKG_TYPE_REQUEST;
    pkg.sequence = ++ctl.sent;
    pkg.body = (void *)body;
    pkg.body_size = (uint32_t)strlen(body);
    if (rpc_clt_send(ctl.clt, &pkg) < 0) {
        fail("can't send");
        nw_loop_break();
    }
}

/* deposit n: of user n / coin_count + 1, in coin n % coin_count */
static void send_deposit(uint32_t n)
{
    char body[256];
    uint32_t user = n / coin_count + 1;
    const bench_coin *coin = &coins[n % coin_count];
    snprintf(body, sizeof(body), "[%u,%u,\"deposit\",%llu,\"%s\",null]", user, coin->id,
            (unsigned long long)(ctl.business + n), coin->amount);
    send_control(CMD_ASSET_UPDATE, body);
}

static void send_status(uint32_t market)
{
    char body[64];
    snprintf(body, sizeof(body), "[%u]", markets[market].id);
    send_control(CMD_MARKET_STATUS, body);
}

static void start_phase(void)
{
    ctl.sent = 0;
    ctl.done = 0;
    ctl.errors = 0;
    switch (ctl.phase) {
    case PHASE_IDS:
        ctl.total = 2;
        send_control(CMD_ASSET_LIST, "[]");
        send_control(CMD_MARKET_LIST, "[]");
        break;
    case PHASE_FUND:
        ctl.total = (uint32_t)opts.users * coin_count;
        while (ctl.sent < ctl.total && ctl.sent < FUND_WINDOW)
            send_deposit(ctl.sent);
        break;
    case PHASE_STATUS:
        ctl.total = (uint32_t)opts.markets;
        ctl.resting = 0;
        for (uint32_t k = 0; k < ctl.total; k++)
            send_status(k);
        break;
    default:
        break;
    }
}

/* the ids of the names: [{"id": 1, "name": "BTC", ...}, ...] */
static int id_of(const json_val *list, const char *name, uint32_t *id)
{
    for (size_t i = 0; i < json_arr_size(list); i++) {
        const json_val *item = json_arr_get(list, i);
        const char *n = json_get_str(json_obj_get(item, "name"));
        if (n && strcmp(n, name) == 0) {
            *id = (uint32_t)json_get_uint(json_obj_get(item, "id"));
            return 0;
        }
    }
    fprintf(stderr, "me_bench: %s is not on the server\n", name);
    return -1;
}

/* the item of market.list with this name */
static const json_val *find_market(const json_val *list, const char *name)
{
    for (size_t i = 0; i < json_arr_size(list); i++) {
        const json_val *item = json_arr_get(list, i);
        const char *n = json_get_str(json_obj_get(item, "name"));
        if (n && strcmp(n, name) == 0)
            return item;
    }
    return NULL;
}

/* give every user this coin too, unless it is there already */
static void add_coin(uint32_t id, const char *name, const char *amount)
{
    for (uint32_t i = 0; i < coin_count; i++)
        if (coins[i].id == id)
            return;
    bench_coin *coin = &coins[coin_count];
    coin->id = id;
    snprintf(coin->name, sizeof(coin->name), "%s", name);
    snprintf(coin->amount, sizeof(coin->amount), "%s", amount);
    coin_count++;
}

/* with --prices: what market.list says of a market of the file */
static int fill_market(const json_val *list, bench_market *m)
{
    const json_val *item = find_market(list, m->name);
    if (item == NULL) {
        fprintf(stderr, "me_bench: %s is not on the server\n", m->name);
        return -1;
    }
    m->id = (uint32_t)json_get_uint(json_obj_get(item, "id"));
    m->price_prec = (int)json_get_int(json_obj_get(item, "price_prec"));
    m->prec = (int)json_get_int(json_obj_get(item, "amount_prec"));

    double mid = round(m->price * pow(10, m->price_prec));
    if (mid <= 2 * BAND_MIN || mid > 1e9) {
        fprintf(stderr, "me_bench: %s: the price %g does not fit %d decimals\n", m->name, m->price, m->price_prec);
        return -1;
    }
    m->mid = (unsigned)mid;
    m->band = m->mid / 1000;        /* 0.1% of the price */
    if (m->band < BAND_MIN)
        m->band = BAND_MIN;

    const char *min_amount = json_get_str(json_obj_get(item, "min_amount"));
    if (min_amount == NULL) {
        fprintf(stderr, "me_bench: %s: no min_amount in market.list\n", m->name);
        return -1;
    }
    double min = round(atof(min_amount) * pow(10, m->prec));
    if (min < 1 || min > 1e7) {
        fprintf(stderr, "me_bench: %s: can't use the min_amount %s\n", m->name, min_amount);
        return -1;
    }
    m->amin = (unsigned)min * 10;
    m->amax = (unsigned)min * 100;
    return 0;
}

/* with --prices: the coins are the stocks of the markets, then the money
 * that is not a stock of any */
static void fill_coins(const json_val *list)
{
    for (int k = 0; k < opts.markets; k++) {
        const bench_market *m = &markets[k];
        const json_val *item = find_market(list, m->name);
        char amount[32];
        char *end = put_fixed(amount, (uint64_t)m->amin / 10 * FUND_MIN_AMOUNTS, m->prec);
        *end = '\0';
        add_coin((uint32_t)json_get_uint(json_obj_get(item, "stock_id")),
                json_get_str(json_obj_get(item, "stock")), amount);
    }
    for (int k = 0; k < opts.markets; k++) {
        const json_val *item = find_market(list, markets[k].name);
        add_coin((uint32_t)json_get_uint(json_obj_get(item, "money_id")),
                json_get_str(json_obj_get(item, "money")), "100000000");
    }
}

static int on_market_list(const json_val *list)
{
    for (int k = 0; k < opts.markets; k++) {
        int ret;
        if (opts.prices)
            ret = fill_market(list, &markets[k]);
        else
            ret = id_of(list, markets[k].name, &markets[k].id);
        if (ret < 0)
            return -1;
    }
    if (opts.prices)
        fill_coins(list);
    return 0;
}

/* with --prices, the coins are from market.list */
static int on_asset_list(const json_val *list)
{
    if (opts.prices)
        return 0;
    for (uint32_t k = 0; k < coin_count; k++)
        if (id_of(list, coins[k].name, &coins[k].id) < 0)
            return -1;
    return 0;
}

static void on_ids_reply(const rpc_pkg *pkg)
{
    json_err err;
    json_val *root = json_parse(pkg->body, pkg->body_size, 0, &err);
    const json_val *list = json_obj_get(root, "result");
    int ret;
    if (pkg->sequence == 1)
        ret = on_asset_list(list);
    else
        ret = on_market_list(list);
    json_free(root);
    if (ret < 0) {
        fail("names missing on the server");
        nw_loop_break();
    }
}

static void on_status_reply(const rpc_pkg *pkg)
{
    const char *o = memmem(pkg->body, pkg->body_size, "\"orders\":", 9);
    uint64_t n = o ? strtoull(o + 9, NULL, 10) : 0;
    uint32_t k = pkg->sequence - 1;
    ctl.resting += n;
    if (opts.markets <= 8 || k == 0)
        printf("%s: %llu resting orders\n", markets[k].name, (unsigned long long)n);
}

static void on_control_reply(nw_ses *ses, rpc_pkg *pkg)
{
    if (pkg->result != 0)
        ctl.errors++;
    ctl.done++;
    switch (ctl.phase) {
    case PHASE_IDS:
        if (pkg->result == 0)
            on_ids_reply(pkg);
        break;
    case PHASE_FUND:
        if (ctl.sent < ctl.total)
            send_deposit(ctl.sent);
        break;
    case PHASE_STATUS:
        if (pkg->result == 0)
            on_status_reply(pkg);
        break;
    default:
        break;
    }
    if (ctl.done == ctl.total)
        nw_loop_break();
}

static void on_control_connect(nw_ses *ses, bool result)
{
    if (!result) {
        fail("can't connect");
        nw_loop_break();
        return;
    }
    start_phase();
}

static void on_end(nw_timer *timer, void *privdata)
{
    __atomic_store_n(&stop_flag, 1, __ATOMIC_RELAXED);
    nw_loop_break();
}

static void on_watch(nw_timer *timer, void *privdata)
{
    if (stopping())
        nw_loop_break();
}

/* run the loop of the main thread until the phase is done */
static int run_phase(int phase)
{
    ctl.phase = phase;
    if (rpc_clt_connected(ctl.clt))
        start_phase();
    else if (rpc_clt_start(ctl.clt) < 0)
        return -1;
    nw_loop_run();
    return stopping() || ctl.done < ctl.total ? -1 : 0;
}

/* run the test for its time, on the threads */
static int run_test(worker *workers, conn *conns)
{
    for (int i = 0, at = 0; i < opts.threads; i++) {
        int n = opts.connections / opts.threads + (i < opts.connections % opts.threads ? 1 : 0);
        workers[i].index = i;
        workers[i].conns = conns + at;
        workers[i].nconns = n;
        at += n;
    }
    measure_from = now() + opts.warmup;
    measure_to = measure_from + opts.seconds;
    for (int i = 0; i < opts.threads; i++)
        pthread_create(&workers[i].thread, NULL, worker_main, &workers[i]);

    /* the main loop keeps the heartbeats of the control client going */
    nw_timer end, watch;
    nw_timer_set(&end, opts.warmup + opts.seconds, false, on_end, NULL);
    nw_timer_start(&end);
    nw_timer_set(&watch, 0.1, true, on_watch, NULL);
    nw_timer_start(&watch);
    nw_loop_run();
    nw_timer_stop(&end);
    nw_timer_stop(&watch);

    __atomic_store_n(&stop_flag, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < opts.threads; i++)
        pthread_join(workers[i].thread, NULL);
    if (now() < measure_to)
        measure_to = now();
    return __atomic_load_n(&failed, __ATOMIC_RELAXED) ? -1 : 0;
}

/*
 * The report.
 */

static void stats_merge(stats *to, const stats *from)
{
    for (int k = 0; k < REQ_KINDS; k++) {
        to->done[k] += from->done[k];
        for (int e = 0; e < CODE_MAX; e++)
            to->codes[k][e] += from->codes[k][e];
    }
    to->cancel_gone += from->cancel_gone;
    to->lost += from->lost;
    hist_merge(&to->latency, &from->latency);
}

static void report(const worker *workers)
{
    static stats all;
    for (int i = 0; i < opts.threads; i++)
        stats_merge(&all, &workers[i].st);

    double elapsed = measure_to - measure_from;
    uint64_t total = all.done[REQ_PUT] + all.done[REQ_CANCEL];
    uint64_t refused = all.codes[REQ_PUT][ERR_BALANCE_NOT_ENOUGH];
    uint64_t errors = 0;
    for (int k = 0; k < REQ_KINDS; k++)
        for (int e = 0; e < CODE_MAX; e++)
            errors += all.codes[k][e];
    errors -= refused;

    if (opts.rate > 0)
        printf("fixed rate %.0f/s; the latency counts from when a request was due\n", opts.rate);
    printf("%d connections x window %d on %d threads, %.1f s: %llu requests done (%.0f/s), "
            "%llu refused for balance, %llu other errors\n", opts.connections, opts.window, opts.threads,
            elapsed, (unsigned long long)total, (double)total / elapsed, (unsigned long long)refused,
            (unsigned long long)errors);
    printf("orders %llu (%.0f/s), cancels %llu (%.0f/s), of which %llu were filled already\n",
            (unsigned long long)all.done[REQ_PUT], (double)all.done[REQ_PUT] / elapsed,
            (unsigned long long)all.done[REQ_CANCEL], (double)all.done[REQ_CANCEL] / elapsed,
            (unsigned long long)all.cancel_gone);
    static const char *kind_names[REQ_KINDS] = { "order", "cancel" };
    for (int k = 0; k < REQ_KINDS; k++)
        for (int e = 1; e < CODE_MAX; e++)
            if (all.codes[k][e])
                printf("%s error %d%s: %llu\n", kind_names[k], e, e == CODE_MAX - 1 ? "+" : "",
                        (unsigned long long)all.codes[k][e]);
    if (all.lost)
        printf("replies to requests no longer tracked: %llu\n", (unsigned long long)all.lost);
    if (opts.rate > 0 && (double)total / elapsed < opts.rate * 0.95)
        printf("the rate was not kept: the server, or --connections x --window in flight, "
                "is too slow for it; the latency is then of the queue\n");
    const histogram *h = &all.latency;
    if (h->total)
        printf("latency: avg %.3f ms, p50 %.3f ms, p90 %.3f ms, p99 %.3f ms, p999 %.3f ms, max %.3f ms\n",
                h->sum / (double)h->total * 1e3, hist_percentile(h, 0.50) * 1e3, hist_percentile(h, 0.90) * 1e3,
                hist_percentile(h, 0.99) * 1e3, hist_percentile(h, 0.999) * 1e3, h->max * 1e3);
}

/*
 * Options and the start.
 */

static void usage(void)
{
    fprintf(stderr,
        "usage: me_bench [options]\n"
        "  -h, --host HOST          server (127.0.0.1)\n"
        "  -p, --port PORT          rpc port (7316)\n"
        "  -c, --connections N      connections (4)\n"
        "  -t, --threads N          threads of the connections (as many as connections, at most 4)\n"
        "  -s, --seconds S          seconds counted (10)\n"
        "  -W, --warmup S           seconds before counting (2 with --depth, else 0)\n"
        "  -w, --window N           requests in flight on a connection; with --rate, at most (100)\n"
        "  -r, --rate N             requests a second in all, at a fixed rate (0: closed loop)\n"
        "  -u, --users N            users (10000)\n"
        "  -U, --split-users        each market has users of its own, the users split evenly (off)\n"
        "  -x, --cross PCT          percent of orders that cross; -1: around the middle (-1)\n"
        "  -m, --markets N          markets (1)\n"
        "  -d, --depth N            resting orders kept on a side of a market, with cancels (0)\n"
        "  -D, --depth-other N      the same for the markets but the first (--depth)\n"
        "  -H, --hot PCT[,PCT...]   percent of orders on the first market, the second ... (-1: all even)\n"
        "  -Z, --zipf S             market k has a share as 1 / (k + 1)^S, depth too (0: off)\n"
        "  -S, --sweep N            orders that cross are N times bigger (1)\n"
        "  -P, --prices FILE        use the markets of FILE, with their prices: all, or the first --markets\n"
        "  -C, --checksum           send packets with a checksum (off)\n");
}

/* "12,12": the percents of the first markets; "-1" is none */
static int parse_hot(const char *arg)
{
    opts.hot_count = 0;
    if (strcmp(arg, "-1") == 0)
        return 0;
    double sum = 0;
    const char *p = arg;
    while (true) {
        char *end;
        double percent = strtod(p, &end);
        if (end == p || !(percent >= 0) || opts.hot_count == HOT_MAX)
            return -1;
        opts.hot[opts.hot_count] = percent;
        opts.hot_count++;
        sum += percent;
        if (*end == '\0')
            break;
        if (*end != ',')
            return -1;
        p = end + 1;
    }
    if (sum > 100)
        return -1;
    return 0;
}

static int parse_options(int argc, char *argv[])
{
    static const struct option longs[] = {
        { "host",        required_argument, NULL, 'h' },
        { "port",        required_argument, NULL, 'p' },
        { "connections", required_argument, NULL, 'c' },
        { "threads",     required_argument, NULL, 't' },
        { "seconds",     required_argument, NULL, 's' },
        { "warmup",      required_argument, NULL, 'W' },
        { "window",      required_argument, NULL, 'w' },
        { "rate",        required_argument, NULL, 'r' },
        { "users",       required_argument, NULL, 'u' },
        { "split-users", no_argument,       NULL, 'U' },
        { "cross",       required_argument, NULL, 'x' },
        { "markets",     required_argument, NULL, 'm' },
        { "depth",       required_argument, NULL, 'd' },
        { "depth-other", required_argument, NULL, 'D' },
        { "hot",         required_argument, NULL, 'H' },
        { "zipf",        required_argument, NULL, 'Z' },
        { "sweep",       required_argument, NULL, 'S' },
        { "prices",      required_argument, NULL, 'P' },
        { "checksum",    no_argument,       NULL, 'C' },
        { "help",        no_argument,       NULL, '?' },
        { NULL, 0, NULL, 0 },
    };
    int ch;
    while ((ch = getopt_long(argc, argv, "h:p:c:t:s:W:w:r:u:Ux:m:d:D:H:Z:S:P:C", longs, NULL)) != -1) {
        switch (ch) {
        case 'h': opts.host = optarg; break;
        case 'p': opts.port = atoi(optarg); break;
        case 'c': opts.connections = atoi(optarg); break;
        case 't': opts.threads = atoi(optarg); break;
        case 's': opts.seconds = atof(optarg); break;
        case 'W': opts.warmup = atof(optarg); break;
        case 'w': opts.window = atoi(optarg); break;
        case 'r': opts.rate = atof(optarg); break;
        case 'u': opts.users = atoi(optarg); break;
        case 'U': opts.split_users = true; break;
        case 'x': opts.cross = atoi(optarg); break;
        case 'm': opts.markets = atoi(optarg); break;
        case 'd': opts.depth = atoi(optarg); break;
        case 'D': opts.depth_other = atoi(optarg); break;
        case 'H':
            if (parse_hot(optarg) < 0) {
                fprintf(stderr, "me_bench: --hot %s is wrong\n", optarg);
                return -1;
            }
            break;
        case 'Z': opts.zipf = atof(optarg); break;
        case 'S': opts.sweep = atoi(optarg); break;
        case 'P': opts.prices = optarg; break;
        case 'C': opts.checksum = true; break;
        default:
            usage();
            return -1;
        }
    }
    if (optind < argc) {
        usage();
        return -1;
    }
    if (opts.threads <= 0)
        opts.threads = opts.connections < 4 ? opts.connections : 4;
    if (opts.threads > opts.connections)
        opts.threads = opts.connections;
    if (opts.depth_other < 0)
        opts.depth_other = opts.depth;
    if (opts.warmup < 0)
        opts.warmup = opts.depth ? 2 : 0;
    if (opts.port <= 0 || opts.connections < 1 || opts.seconds <= 0 || opts.window < 1 || opts.users < 1 ||
            opts.cross > 100 || opts.markets < 0 || opts.markets > MARKETS_MAX || opts.depth < 0 ||
            opts.zipf < 0 || opts.sweep < 1 || opts.rate < 0) {
        fprintf(stderr, "me_bench: an option is out of range\n");
        return -1;
    }
    return 0;
}

/* with --zipf: the share and the depth of each market by its weight
 * 1 / (k + 1)^S, the first market's being 1 */
static void spread_zipf(void)
{
    double sum = 0;
    for (int k = 0; k < opts.markets; k++)
        sum += 1.0 / pow(k + 1, opts.zipf);

    double end = 0;
    for (int k = 0; k < opts.markets; k++) {
        double weight = 1.0 / pow(k + 1, opts.zipf);
        end += weight / sum;
        markets[k].share_end = end;
        markets[k].depth = opts.depth_other + (int)((opts.depth - opts.depth_other) * weight);
    }
    markets[opts.markets - 1].share_end = 1.0;

    int top5 = opts.markets < 5 ? opts.markets : 5;
    int top10 = opts.markets < 10 ? opts.markets : 10;
    printf("zipf %.2f: the first market has %.1f%% of the orders, the first 5 %.1f%%, the first 10 %.1f%%\n",
            opts.zipf, markets[0].share_end * 100, markets[top5 - 1].share_end * 100,
            markets[top10 - 1].share_end * 100);
}

/* with --hot: the first markets have the percents given, the others the
 * rest, even. With no other market, the last one takes the rest */
static int spread_hot(void)
{
    if (opts.hot_count > opts.markets) {
        fprintf(stderr, "me_bench: --hot has %d percents for %d markets\n", opts.hot_count, opts.markets);
        return -1;
    }
    double rest = 1.0;
    for (int k = 0; k < opts.hot_count; k++)
        rest -= opts.hot[k] / 100;

    double end = 0;
    for (int k = 0; k < opts.markets; k++) {
        if (k < opts.hot_count)
            end += opts.hot[k] / 100;
        else
            end += rest / (opts.markets - opts.hot_count);
        markets[k].share_end = end;
    }
    markets[opts.markets - 1].share_end = 1.0;
    return 0;
}

/* the markets and prices of the --prices file */
static int load_prices(void)
{
    json_val *root = cfg_load_file(opts.prices);
    if (root == NULL)
        return -1;      /* said on stderr */
    int ret = -1;
    int count = (int)json_arr_size(root);
    if (count < 1 || count > MARKETS_MAX || opts.markets > count) {
        fprintf(stderr, "me_bench: %s has %d markets\n", opts.prices, count);
        goto out;
    }
    if (opts.markets == 0)
        opts.markets = count;
    markets = calloc((size_t)opts.markets, sizeof(bench_market));
    coins = calloc((size_t)opts.markets * 2, sizeof(bench_coin));
    if (markets == NULL || coins == NULL)
        goto out;
    for (int k = 0; k < opts.markets; k++) {
        const json_val *item = json_arr_get(root, (size_t)k);
        const char *name = json_get_str(json_obj_get(item, "name"));
        const char *price = json_get_str(json_obj_get(item, "price"));
        if (name == NULL || price == NULL) {
            fprintf(stderr, "me_bench: %s: item %d needs a name and a price\n", opts.prices, k);
            goto out;
        }
        snprintf(markets[k].name, sizeof(markets[k].name), "%s", name);
        markets[k].price = atof(price);
    }
    ret = 0;

out:
    json_free(root);
    return ret;
}

/* without --prices: the four markets, and copies of them */
static int copy_templates(void)
{
    if (opts.markets == 0)
        opts.markets = 1;
    markets = calloc((size_t)opts.markets, sizeof(bench_market));
    coins = calloc(1, sizeof(coin_templates));
    if (markets == NULL || coins == NULL)
        return -1;
    for (int k = 0; k < opts.markets; k++) {
        markets[k] = templates[k % 4];
        if (k >= 4)
            snprintf(markets[k].name, sizeof(markets[k].name), "%s%d", templates[k % 4].name, k);
    }
    memcpy(coins, coin_templates, sizeof(coin_templates));
    coin_count = sizeof(coin_templates) / sizeof(coin_templates[0]);
    return 0;
}

static int make_markets(void)
{
    int ret;
    if (opts.prices)
        ret = load_prices();
    else
        ret = copy_templates();
    if (ret < 0)
        return -1;
    if (opts.split_users && opts.users < opts.markets) {
        fprintf(stderr, "me_bench: --split-users needs a user for each market\n");
        return -1;
    }
    for (int k = 0; k < opts.markets; k++) {
        if (k == 0)
            markets[k].depth = opts.depth;
        else
            markets[k].depth = opts.depth_other;
    }
    if (opts.zipf > 0)
        spread_zipf();
    else if (opts.hot_count > 0)
        return spread_hot();
    return 0;
}

int main(int argc, char *argv[])
{
    if (parse_options(argc, argv) < 0)
        return 1;
    if (make_markets() < 0)
        return 1;
    rpc_set_checksum(opts.checksum);

    rpc_clt_type type;
    memset(&type, 0, sizeof(type));
    type.on_recv_pkg = on_control_reply;
    type.on_connect = on_control_connect;
    type.on_error_msg = on_error_msg;
    ctl.clt = make_client("control", &type, NULL);
    if (ctl.clt == NULL) {
        fprintf(stderr, "me_bench: can't make a client\n");
        return 1;
    }
    ctl.business = (uint64_t)time(NULL) * 1000000;
    if (run_phase(PHASE_IDS) < 0 || ctl.errors) {
        fprintf(stderr, "me_bench: the ids of the assets and markets are not known\n");
        return 1;
    }
    if (run_phase(PHASE_FUND) < 0) {
        fprintf(stderr, "me_bench: funding the users failed\n");
        return 1;
    }
    printf("%d users funded%s\n", opts.users, ctl.errors ? ", with errors" : "");
    if (opts.prices)
        printf("%u coins a user, %d markets of %s\n", coin_count, opts.markets, opts.prices);

    worker *workers = calloc((size_t)opts.threads, sizeof(worker));
    conn *conns = calloc((size_t)opts.connections, sizeof(conn));
    if (workers == NULL || conns == NULL)
        return 1;
    if (run_test(workers, conns) < 0)
        return 1;
    report(workers);

    __atomic_store_n(&stop_flag, 0, __ATOMIC_RELAXED);
    if (run_phase(PHASE_STATUS) == 0)
        printf("%d markets, %llu resting orders in all\n", opts.markets, (unsigned long long)ctl.resting);

    rpc_clt_release(ctl.clt);
    free(workers);
    free(conns);
    free(markets);
    free(coins);
    nw_loop_release();
    return 0;
}
