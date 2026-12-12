/*
 * Load test of matchengine: limit orders of many users on one market, from
 * several connections, each with a window of requests in flight.
 *
 *     me_bench <host> <port> <connections> <seconds> [window] [users] [cross%] [markets] [depth]
 *              [hot%] [depth_other]
 *
 * hot%: the share of the orders that go to the first market (BTCUSDT), the
 * rest spread evenly on the others; without it, all markets alike.
 * depth_other: the depth of the markets but the first (depth by default).
 *
 * depth: the resting orders to keep on each side of each market (0, the
 * default: never cancel). Each connection keeps its share: once it has
 * more resting orders on a side than that, it cancels one of them, picked
 * at random, in place of the next order. The first two seconds fill the
 * books and are not counted.
 *
 * markets: how many markets the orders go to, one of them at random for
 * each order (1 by default: BTCUSDT). The first four are BTCUSDT, ETHUSDT,
 * BCHUSDT, LTCUSDT; past them, copies of these four named BTCUSDT4,
 * ETHUSDT5 ..., which the server must have configured.
 *
 * Without cross%, prices are drawn around 50000, so that about half of the
 * orders deal. With it, an order crosses the book (a bid at 50100, an ask
 * at 49900) with that probability, and else rests on its side without
 * crossing (asks above 50000, bids below). It prints the orders done a
 * second and the latency of a request.
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdint.h>
# include <time.h>
# include <unistd.h>
# include <pthread.h>
# include <netdb.h>
# include <arpa/inet.h>
# include <netinet/tcp.h>
# include <sys/socket.h>

# pragma pack(1)
typedef struct head {
    uint32_t magic, command;
    uint16_t pkg_type, ext_size;
    uint32_t result, crc32, sequence;
    uint64_t req_id;
    uint32_t body_size, resv;
} head;
# pragma pack()

static const char *host;
static int port, conns, seconds, window = 100, users = 10000;
static int cross = -1;      /* percent of orders that cross, -1: prices around the middle */
static int nmarkets = 1;
static int depth;           /* resting orders a side of a market, 0: no cancels */
static int depth_other = -1;    /* of the markets but the first, -1: as depth */
static int hot = -1;        /* percent of orders to the first market, -1: even */
static volatile double measure_from;    /* counted from then on */

/* the markets: middle price in cents, amount decimals, amount range in
 * units of those decimals */
typedef struct bench_market {
    char        name[32];
    unsigned    mid;
    int         prec;
    unsigned    amin, amax;
} bench_market;

static const bench_market templates[] = {
    { "BTCUSDT", 5000000, 6, 1000, 9999 },     /* 0.001 .. 0.01 BTC at 50000 */
    { "ETHUSDT",  300000, 5, 1000, 9999 },     /* 0.01 .. 0.1 ETH at 3000 */
    { "BCHUSDT",   40000, 4, 1000, 9999 },     /* 0.1 .. 1 BCH at 400 */
    { "LTCUSDT",    8000, 3,  500, 5000 },     /* 0.5 .. 5 LTC at 80 */
};

/* the markets of the run: the four above, then copies of them named
 * BTCUSDT4, ETHUSDT5 ... (the server must have them configured) */
static bench_market *markets;

static volatile int stop;

typedef struct stats {
    uint64_t ok, err, balance;
    uint64_t puts, cancels, cancel_gone;    /* cancel_gone: dealt before the cancel came */
    uint64_t codes[2][32];      /* errors by request (order, cancel) and code, 31: any above */
    double  *lat;
    size_t   nlat, cap;
} stats;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int connect_to(void)
{
    struct addrinfo hints = { 0 }, *res;
    hints.ai_socktype = SOCK_STREAM;
    char p[16];
    snprintf(p, sizeof(p), "%d", port);
    if (getaddrinfo(host, p, &hints, &res) != 0)
        return -1;
    int fd = socket(res->ai_family, SOCK_STREAM, 0);
    if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        perror("connect");
        exit(1);
    }
    freeaddrinfo(res);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

static void write_all(int fd, const char *buf, size_t n)
{
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, buf + done, n - done);
        if (w <= 0) {
            perror("write");
            exit(1);
        }
        done += (size_t)w;
    }
}

/* add a request to out, which has room for one more (1024 bytes) */
static size_t put_pkg(char *out, uint32_t command, uint32_t seq, const char *body)
{
    head h = { 0x6d637072, command, 0, 0, 0, 0, seq, seq, (uint32_t)strlen(body), 0 };
    memcpy(out, &h, sizeof(h));
    memcpy(out + sizeof(h), body, h.body_size);
    return sizeof(h) + h.body_size;
}

static void send_pkg(int fd, uint32_t command, uint32_t seq, const char *body)
{
    char buf[1024];
    write_all(fd, buf, put_pkg(buf, command, seq, body));
}

typedef struct reader {
    int    fd;
    char  *buf;
    size_t size, used, off;     /* off: where the next reply starts */
} reader;

/* the next reply that is already read, without reading: 1 if there is
 * one, 0 if not. body points into the buffer, up to the next call. */
static int next_reply(reader *r, uint32_t *seq, int *error, uint32_t *command, const char **body, size_t *len)
{
    if (r->used - r->off < sizeof(head))
        return 0;
    head h;
    memcpy(&h, r->buf + r->off, sizeof(h));
    size_t n = sizeof(h) + h.ext_size + h.body_size;
    if (r->used - r->off < n)
        return 0;
    *seq = h.sequence;
    *command = h.command;
    *error = (int)h.result;
    *body = r->buf + r->off + sizeof(h) + h.ext_size;
    *len = h.body_size;
    r->off += n;
    return 1;
}

/* read more, after the replies already taken; -1 if closed */
static int fill(reader *r)
{
    if (r->off) {
        memmove(r->buf, r->buf + r->off, r->used - r->off);
        r->used -= r->off;
        r->off = 0;
    }
    if (r->used >= sizeof(head)) {
        head h;
        memcpy(&h, r->buf, sizeof(h));
        size_t n = sizeof(h) + h.ext_size + h.body_size;
        if (n > r->size) {
            r->size = n * 2;
            r->buf = realloc(r->buf, r->size);
        }
    }
    ssize_t got = read(r->fd, r->buf + r->used, r->size - r->used);
    if (got <= 0)
        return -1;
    r->used += (size_t)got;
    return 0;
}

/* the next reply, reading as needed; -1 if closed */
static int read_reply(reader *r, uint32_t *seq, int *error, uint32_t *command)
{
    const char *body;
    size_t len;
    while (!next_reply(r, seq, error, command, &body, &len))
        if (fill(r) < 0)
            return -1;
    return 0;
}

static uint32_t rnd(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return (uint32_t)(*s >> 32);
}

static void order_body(char *body, size_t size, uint64_t *seed, int mk, int side, uint32_t user)
{
    const struct bench_market *m = &markets[mk];
    unsigned amount = m->amin + rnd(seed) % (m->amax - m->amin + 1);
    unsigned band = m->mid / 1000;                              /* 0.1% of the price */
    unsigned price;                                             /* in cents */
    if (cross < 0) {
        price = m->mid - band + rnd(seed) % (2 * band + 1);     /* around the middle */
    } else if (rnd(seed) % 10000 < (unsigned)cross * 100) {
        price = side == 1 ? m->mid - 2 * band : m->mid + 2 * band;  /* takes the best of the other side */
    } else {
        unsigned off = 1 + rnd(seed) % band;                    /* away from the middle */
        price = side == 1 ? m->mid + off : m->mid - off;
    }
    unsigned scale = 1;
    for (int i = 0; i < m->prec; i++)
        scale *= 10;
    snprintf(body, size, "[%u,\"%s\",%d,\"%u.%0*u\",\"%u.%02u\",\"bench\"]",
            user, m->name, side, amount / scale, m->prec, amount % scale, price / 100, price % 100);
}

/* a resting order of this connection */
typedef struct resting {
    uint64_t id;
    uint32_t user;
} resting;

typedef struct side_book {
    resting *items;
    size_t   count, cap;
} side_book;

/* what a request in flight was */
typedef struct inflight {
    double   sent;
    uint16_t market;
    uint8_t  cancel, side;
} inflight;

/* the order id and whether it rests, from the reply of an order */
static int parse_order(const char *body, size_t len, uint64_t *id, int *rests)
{
    const char *end = body + len;
    const char *p = memmem(body, len, "\"result\"", 8);
    if (p == NULL || (p = memmem(p, (size_t)(end - p), "\"id\":", 5)) == NULL)
        return -1;
    *id = strtoull(p + 5, NULL, 10);
    if ((p = memmem(p, (size_t)(end - p), "\"left\":\"", 8)) == NULL)
        return -1;
    *rests = strtod(p + 8, NULL) != 0;
    return 0;
}

/* the market of the next order */
static int pick_market(uint64_t *seed)
{
    if (hot < 0 || nmarkets == 1)
        return (int)(rnd(seed) % (uint32_t)nmarkets);
    if (rnd(seed) % 100 < (uint32_t)hot)
        return 0;
    return 1 + (int)(rnd(seed) % (uint32_t)(nmarkets - 1));
}

/* one connection: keep `window` requests in flight */
static void *worker(void *arg)
{
    stats *st = arg;
    int fd = connect_to();
    reader r = { fd, malloc(1 << 16), 1 << 16, 0, 0 };
    uint64_t seed = 0x9E3779B97F4A7C15ULL * (uint64_t)(uintptr_t)arg;
    size_t ring = (size_t)window * 4;
    inflight *fl = calloc(ring, sizeof(inflight));
    side_book (*books)[2] = calloc((size_t)nmarkets, sizeof(*books));
    size_t share = depth ? ((size_t)depth + (size_t)conns - 1) / (size_t)conns : 0;
    size_t share_other = depth ? ((size_t)depth_other + (size_t)conns - 1) / (size_t)conns : 0;
    char *out = malloc((size_t)window * 1024 + 1024);
    size_t out_len = 0;
    uint32_t seq = 0;
    double last_hb = now();
    char body[256];

    /* the next request, added to out */
    #define NEXT_REQUEST(t) do {                                                    \
        int mk_ = pick_market(&seed);                                             \
        int sd_ = (int)(rnd(&seed) & 1);                                          \
        side_book *b_ = &books[mk_][sd_];                                         \
        inflight *f_ = &fl[++seq % ring];                                         \
        f_->sent = (t);                                                           \
        f_->market = (uint16_t)mk_;                                               \
        f_->side = (uint8_t)sd_;                                                  \
        if (share && b_->count > (mk_ ? share_other : share)) {                   \
            size_t k_ = rnd(&seed) % b_->count;                                   \
            resting o_ = b_->items[k_];                                           \
            b_->items[k_] = b_->items[--b_->count];                               \
            snprintf(body, sizeof(body), "[%u,\"%s\",%llu]", o_.user,              \
                    markets[mk_].name, (unsigned long long)o_.id);                \
            f_->cancel = 1;                                                       \
            out_len += put_pkg(out + out_len, 203, seq, body);                    \
        } else {                                                                  \
            order_body(body, sizeof(body), &seed, mk_, sd_ + 1,                   \
                    1 + rnd(&seed) % (uint32_t)users);                            \
            f_->cancel = 0;                                                       \
            out_len += put_pkg(out + out_len, 201, seq, body);                    \
        }                                                                         \
    } while (0)

    for (int i = 0; i < window; i++)
        NEXT_REQUEST(now());
    write_all(fd, out, out_len);
    out_len = 0;

    while (!stop) {
        if (fill(&r) < 0)
            break;
        double t = now();
        uint32_t s, command;
        int error;
        const char *rb;
        size_t len;
        while (next_reply(&r, &s, &error, &command, &rb, &len)) {
            if (command == 0)
                continue;   /* heartbeat */
            inflight *f = &fl[s % ring];
            if (!f->cancel && error == 0 && share) {
                uint64_t id;
                int rests;
                if (parse_order(rb, len, &id, &rests) == 0 && rests) {
                    side_book *b = &books[f->market][f->side];
                    if (b->count == b->cap) {
                        b->cap = b->cap ? b->cap * 2 : 1024;
                        b->items = realloc(b->items, b->cap * sizeof(resting));
                    }
                    uint32_t user;
                    /* the user is in the reply too */
                    const char *u = memmem(rb, len, "\"user\":", 7);
                    user = u ? (uint32_t)strtoul(u + 7, NULL, 10) : 0;
                    b->items[b->count++] = (resting){ id, user };
                }
            }
            if (t >= measure_from) {
                if (f->cancel) {
                    st->cancels++;
                    if (error == 12)
                        st->cancel_gone++;
                } else {
                    st->puts++;
                }
                if (error == 0 || (f->cancel && error == 12))
                    st->ok++;
                else if (error == 10)
                    st->balance++;
                else
                    st->err++;
                if (error)
                    st->codes[f->cancel][error < 31 ? error : 31]++;
                if (st->nlat == st->cap) {
                    st->cap = st->cap ? st->cap * 2 : 1 << 16;
                    st->lat = realloc(st->lat, st->cap * sizeof(double));
                }
                st->lat[st->nlat++] = t - f->sent;
            }
            NEXT_REQUEST(t);
        }
        if (t - last_hb > 1.0) {
            out_len += put_pkg(out + out_len, 0, 0, "");
            last_hb = t;
        }
        if (out_len) {
            write_all(fd, out, out_len);
            out_len = 0;
        }
    }
    #undef NEXT_REQUEST
    close(fd);
    return NULL;
}

static int dcmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char *argv[])
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s <host> <port> <connections> <seconds> [window] [users] [cross%%] [markets] [depth]\n", argv[0]);
        return 1;
    }
    host = argv[1];
    port = atoi(argv[2]);
    conns = atoi(argv[3]);
    seconds = atoi(argv[4]);
    if (argc > 5)
        window = atoi(argv[5]);
    if (argc > 6)
        users = atoi(argv[6]);
    if (argc > 7)
        cross = atoi(argv[7]);
    if (argc > 8)
        nmarkets = atoi(argv[8]);
    if (nmarkets < 1 || nmarkets > 4096)
        nmarkets = 1;
    markets = calloc((size_t)nmarkets, sizeof(bench_market));
    for (int k = 0; k < nmarkets; k++) {
        markets[k] = templates[k % 4];
        if (k >= 4)
            snprintf(markets[k].name, sizeof(markets[k].name), "%s%d", templates[k % 4].name, k);
    }
    if (argc > 9)
        depth = atoi(argv[9]);
    if (argc > 10)
        hot = atoi(argv[10]);
    if (argc > 11)
        depth_other = atoi(argv[11]);
    if (depth_other < 0)
        depth_other = depth;

    /* money for every user, in flight too */
    int fd = connect_to();
    reader r = { fd, malloc(1 << 16), 1 << 16, 0, 0 };
    char body[256];
    uint32_t seq = 0, done = 0;
    uint64_t business = (uint64_t)time(NULL) * 1000000;
    for (int u = 1; u <= users; u++) {
        snprintf(body, sizeof(body), "[%d,\"USDT\",\"deposit\",%llu,\"100000000\",null]", u, (unsigned long long)business + u * 8);
        send_pkg(fd, 104, ++seq, body);
        static const char *coins[] = { "BTC", "ETH", "BCH", "LTC" };
        static const char *amounts[] = { "10000", "100000", "1000000", "1000000" };
        for (int k = 0; k < 4; k++) {
            snprintf(body, sizeof(body), "[%d,\"%s\",\"deposit\",%llu,\"%s\",null]", u, coins[k],
                    (unsigned long long)business + u * 8 + 1 + k, amounts[k]);
            send_pkg(fd, 104, ++seq, body);
        }
        while (seq - done > 1000) {
            uint32_t s, c;
            int e;
            if (read_reply(&r, &s, &e, &c) < 0)
                return 1;
            if (c)
                done++;
        }
    }
    while (done < seq) {
        uint32_t s, c;
        int e;
        if (read_reply(&r, &s, &e, &c) < 0)
            return 1;
        if (c)
            done++;
    }
    close(fd);
    printf("%d users funded\n", users);

    pthread_t *th = calloc((size_t)conns, sizeof(pthread_t));
    stats *st = calloc((size_t)conns, sizeof(stats));
    double warm = depth ? 2 : 0;
    measure_from = now() + warm;
    for (int i = 0; i < conns; i++)
        pthread_create(&th[i], NULL, worker, &st[i]);
    sleep((unsigned)(seconds + warm));
    stop = 1;
    double elapsed = now() - measure_from;
    for (int i = 0; i < conns; i++)
        pthread_cancel(th[i]);
    for (int i = 0; i < conns; i++)
        pthread_join(th[i], NULL);

    uint64_t ok = 0, err = 0, bal = 0, puts = 0, cancels = 0, gone = 0;
    size_t n = 0;
    for (int i = 0; i < conns; i++) {
        puts += st[i].puts;
        cancels += st[i].cancels;
        gone += st[i].cancel_gone;
        ok += st[i].ok;
        err += st[i].err;
        bal += st[i].balance;
        n += st[i].nlat;
    }
    double *all = malloc(n * sizeof(double));
    size_t k = 0;
    for (int i = 0; i < conns; i++) {
        memcpy(all + k, st[i].lat, st[i].nlat * sizeof(double));
        k += st[i].nlat;
    }
    qsort(all, n, sizeof(double), dcmp);
    double sum = 0;
    for (size_t i = 0; i < n; i++)
        sum += all[i];
    printf("%d connections x window %d, %.1f s: %llu requests done (%.0f/s), %llu refused for balance, %llu other errors\n",
            conns, window, elapsed, (unsigned long long)ok, ok / elapsed, (unsigned long long)bal, (unsigned long long)err);
    printf("orders %llu (%.0f/s), cancels %llu (%.0f/s), of which %llu had dealt already\n",
            (unsigned long long)puts, puts / elapsed, (unsigned long long)cancels, cancels / elapsed, (unsigned long long)gone);
    for (int c = 0; c < 2; c++)
        for (int e = 1; e < 32; e++) {
            uint64_t sum_e = 0;
            for (int i = 0; i < conns; i++)
                sum_e += st[i].codes[c][e];
            if (sum_e)
                printf("%s error %d%s: %llu\n", c ? "cancel" : "order", e, e == 31 ? "+" : "",
                        (unsigned long long)sum_e);
        }
    if (n)
        printf("latency: avg %.3f ms, p50 %.3f ms, p99 %.3f ms, max %.3f ms\n", sum / n * 1000,
                all[n / 2] * 1000, all[n * 99 / 100] * 1000, all[n - 1] * 1000);

    /* the books at the end */
    fd = connect_to();
    r = (reader){ fd, r.buf, r.size, 0, 0 };
    uint64_t total_resting = 0;
    for (int k = 0; k < nmarkets; k++) {
        snprintf(body, sizeof(body), "[\"%s\"]", markets[k].name);
        send_pkg(fd, 303, (uint32_t)(k + 1), body);
        uint32_t s, c;
        int e;
        const char *rb;
        size_t len;
        while (!next_reply(&r, &s, &e, &c, &rb, &len) || c == 0)
            if (r.used - r.off < sizeof(head) && fill(&r) < 0)
                return 1;
        const char *o = memmem(rb, len, "\"orders\":", 9);
        uint64_t cnt = o ? strtoull(o + 9, NULL, 10) : 0;
        total_resting += cnt;
        if (nmarkets <= 8 || k == 0)
            printf("%s: %llu resting orders\n", markets[k].name, (unsigned long long)cnt);
    }
    printf("%d markets, %llu resting orders in all\n", nmarkets, (unsigned long long)total_resting);
    close(fd);
    return 0;
}
