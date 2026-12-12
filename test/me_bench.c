/*
 * Load test of matchengine: limit orders of many users on one market, from
 * several connections, each with a window of requests in flight.
 *
 *     me_bench <host> <port> <connections> <seconds> [window] [users] [cross%] [markets]
 *
 * markets: how many of BTCUSDT, ETHUSDT, BCHUSDT, LTCUSDT the orders go to,
 * one of them at random for each order (1 by default: BTCUSDT).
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

/* the markets: middle price in cents, amount decimals, amount range in
 * units of those decimals */
static const struct bench_market {
    const char *name;
    unsigned    mid;
    int         prec;
    unsigned    amin, amax;
} markets[] = {
    { "BTCUSDT", 5000000, 6, 1000, 9999 },     /* 0.001 .. 0.01 BTC at 50000 */
    { "ETHUSDT",  300000, 5, 1000, 9999 },     /* 0.01 .. 0.1 ETH at 3000 */
    { "BCHUSDT",   40000, 4, 1000, 9999 },     /* 0.1 .. 1 BCH at 400 */
    { "LTCUSDT",    8000, 3,  500, 5000 },     /* 0.5 .. 5 LTC at 80 */
};
static volatile int stop;

typedef struct stats {
    uint64_t ok, err, balance;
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

static void send_pkg(int fd, uint32_t command, uint32_t seq, const char *body)
{
    char buf[1024];
    head h = { 0x6d637072, command, 0, 0, 0, 0, seq, seq, (uint32_t)strlen(body), 0 };
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), body, h.body_size);
    size_t n = sizeof(h) + h.body_size, done = 0;
    while (done < n) {
        ssize_t w = write(fd, buf + done, n - done);
        if (w <= 0) {
            perror("write");
            exit(1);
        }
        done += (size_t)w;
    }
}

typedef struct reader {
    int    fd;
    char  *buf;
    size_t size, used;
} reader;

/* the next reply: its sequence and whether it is an error; -1 if closed */
static int read_reply(reader *r, uint32_t *seq, int *error, uint32_t *command)
{
    for (;;) {
        if (r->used >= sizeof(head)) {
            head h;
            memcpy(&h, r->buf, sizeof(h));
            size_t n = sizeof(h) + h.ext_size + h.body_size;
            if (r->used >= n) {
                *seq = h.sequence;
                *command = h.command;
                *error = h.result;
                memmove(r->buf, r->buf + n, r->used - n);
                r->used -= n;
                return 0;
            }
            if (n > r->size) {
                r->size = n * 2;
                r->buf = realloc(r->buf, r->size);
            }
        }
        ssize_t got = read(r->fd, r->buf + r->used, r->size - r->used);
        if (got <= 0)
            return -1;
        r->used += (size_t)got;
    }
}

static uint32_t rnd(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return (uint32_t)(*s >> 32);
}

static void order_body(char *body, size_t size, uint64_t *seed)
{
    const struct bench_market *m = &markets[rnd(seed) % (uint32_t)nmarkets];
    uint32_t user = 1 + rnd(seed) % (uint32_t)users;
    int side = 1 + (int)(rnd(seed) & 1);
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

/* one connection: keep `window` orders in flight */
static void *worker(void *arg)
{
    stats *st = arg;
    int fd = connect_to();
    reader r = { fd, malloc(1 << 16), 1 << 16, 0 };
    uint64_t seed = 0x9E3779B97F4A7C15ULL * (uint64_t)(uintptr_t)arg;
    double *sent = calloc((size_t)window * 4, sizeof(double));
    uint32_t seq = 0;
    double last_hb = now();
    char body[256];

    for (int i = 0; i < window; i++) {
        order_body(body, sizeof(body), &seed);
        seq++;
        sent[seq % ((size_t)window * 4)] = now();
        send_pkg(fd, 201, seq, body);
    }
    while (!stop) {
        uint32_t s, command;
        int error;
        if (read_reply(&r, &s, &error, &command) < 0)
            break;
        if (command == 0)
            continue;   /* heartbeat */
        double t = now();
        if (error == 0)
            st->ok++;
        else if (error == 10)
            st->balance++;
        else
            st->err++;
        if (st->nlat == st->cap) {
            st->cap = st->cap ? st->cap * 2 : 1 << 16;
            st->lat = realloc(st->lat, st->cap * sizeof(double));
        }
        st->lat[st->nlat++] = t - sent[s % ((size_t)window * 4)];

        if (t - last_hb > 1.0) {
            send_pkg(fd, 0, 0, "");
            last_hb = t;
        }
        order_body(body, sizeof(body), &seed);
        seq++;
        sent[seq % ((size_t)window * 4)] = t;
        send_pkg(fd, 201, seq, body);
    }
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
        fprintf(stderr, "usage: %s <host> <port> <connections> <seconds> [window] [users] [cross%%] [markets]\n", argv[0]);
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
    if (nmarkets < 1 || nmarkets > 4)
        nmarkets = 1;

    /* money for every user, in flight too */
    int fd = connect_to();
    reader r = { fd, malloc(1 << 16), 1 << 16, 0 };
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
    double t0 = now();
    for (int i = 0; i < conns; i++)
        pthread_create(&th[i], NULL, worker, &st[i]);
    sleep((unsigned)seconds);
    stop = 1;
    double elapsed = now() - t0;
    for (int i = 0; i < conns; i++)
        pthread_cancel(th[i]);
    for (int i = 0; i < conns; i++)
        pthread_join(th[i], NULL);

    uint64_t ok = 0, err = 0, bal = 0;
    size_t n = 0;
    for (int i = 0; i < conns; i++) {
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
    printf("%d connections x window %d, %.1f s: %llu orders done (%.0f/s), %llu refused for balance, %llu other errors\n",
            conns, window, elapsed, (unsigned long long)ok, ok / elapsed, (unsigned long long)bal, (unsigned long long)err);
    if (n)
        printf("latency: avg %.3f ms, p50 %.3f ms, p99 %.3f ms, max %.3f ms\n", sum / n * 1000,
                all[n / 2] * 1000, all[n * 99 / 100] * 1000, all[n - 1] * 1000);
    return 0;
}
