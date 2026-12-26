/*
 * Snapshots, see me_snapshot.h.
 *
 * A snapshot file, snapshot/<time>.snap, the time it was taken in UTC as
 * YYYYMMDD-HHMMSS:
 *
 *   | "MESNAP01" | index u64 | items ... | 0 u8 | crc32 u32 of all before |
 *
 * index is the sequence number the snapshot is of: the order of the
 * snapshots, and the binlog that follows one, are found from it, read
 * from the head of the file, never from the name (a clock can go back).
 * An item is a binlog type (u8), the size of its payload (u32) and the
 * payload as the binlog record of that type has it.
 *
 * Next to it, snapshot/<time>.summary.json: the totals of each asset
 * over all users, for a reconciliation outside, a check that the frozen
 * balances are what the resting orders hold, and the book of each market
 * in figures. It goes with its snapshot when that one is removed.
 *
 * The threads, and the part of this file each one runs:
 *
 *   the main one   starts a snapshot: meets the writers and the readers at
 *                  a barrier, forks, lets them go; later reaps the child and
 *                  removes old snapshots. And a restore, at the start,
 *                  before the other threads run
 *   the writers    wait at the barrier (snapshot_barrier), on a task
 *   and readers    of the main thread, between two requests
 *   the child      writes the files, from its copy of the memory
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <stdbool.h>
# include <errno.h>
# include <fcntl.h>
# include <time.h>
# include <unistd.h>
# include <dirent.h>
# include <inttypes.h>
# include <pthread.h>
# include <sys/stat.h>
# include <sys/wait.h>
# include <zlib.h>

# include "me_snapshot.h"
# include "me_config.h"
# include "me_binlog.h"
# include "me_balance.h"
# include "me_order.h"
# include "me_market.h"
# include "me_asset.h"
# include "me_funds.h"
# include "me_writer.h"
# include "me_reader.h"
# include "nw_timer.h"
# include "ut_pack.h"
# include "nw_log.h"
# include "ut_misc.h"
# include "ut_json.h"
# include "nw_loop.h"

# define SNAP_MAGIC "MESNAP01"
# define ITEM_HEAD  5           /* of an item: its type u8 and size u32 */

/* the exit status of the child */
# define CHILD_OK           0   /* the snapshot and its summary */
# define CHILD_FAILED       1   /* no snapshot */
# define CHILD_NO_SUMMARY   2   /* the snapshot, without a summary */
# define CHILD_FROZEN_DIFF  3   /* both, and the frozen balances are not what the orders hold */

/* what the child writes, in memory first */
typedef struct out_buf {
    char  *data;
    size_t size;
    size_t cap;
    bool   lost;            /* an item could not be put: the snapshot is not to be used */
} out_buf;

/* the totals of an asset, for the summary */
typedef struct asset_total {
    dec_t available;        /* of all users, the system user too */
    dec_t frozen;
    dec_t order_frozen;     /* what the resting orders hold: the stock of asks, the money of bids */
} asset_total;

/* the resting orders of a market, for the summary */
typedef struct market_total {
    dec_t ask_amount;       /* what is left of the asks, in the stock (amount_prec) */
    dec_t bid_amount;       /* what is left of the bids, in the stock (amount_prec) */
    dec_t ask_frozen;       /* what the asks hold, of the stock */
    dec_t bid_frozen;       /* what the bids hold, of the money */
} market_total;

/* what the child makes: the snapshot, and the totals of its summary */
typedef struct snap_out {
    out_buf       buf;
    asset_total  *totals;   /* one an asset, in the order of asset_at */
    market_total *books;    /* one a market, in the order of market_at */
    bool          overflow; /* a total does not fit in a dec_t: no summary */
} snap_out;

# define SNAP_NAME_SIZE 32          /* YYYYMMDD-HHMMSS, and room */

/* a snapshot in the directory */
typedef struct snap_file {
    uint64_t index;                 /* from the head of the file; 0 if it can't be read */
    char     name[SNAP_NAME_SIZE];  /* the time, without ".snap" */
    char     path[1400];
} snap_file;

/* set by the main thread at the start, only read after that */
static char snap_dir[1024];

/* the barrier, where the main thread, the writers and the readers meet;
 * barrier_index is set by the main thread before it lets them go, and
 * read by the writers after */
static pthread_barrier_t arrived;
static pthread_barrier_t released;
static uint64_t          barrier_index;

/* the main thread only */
static pid_t       child;               /* the process writing a snapshot, 0 for none */
static uint64_t    child_index;         /* the sequence number of what it writes */
static uint64_t    last_index;          /* of the last snapshot written */
static nw_timer    snapshot_timer;      /* a snapshot every snapshot_interval seconds */
static nw_timer    reap_timer;          /* looks for the end of the child */


/*
 * The child process: writing the file, from its copy of the memory. Only
 * the state and plain system calls: the other threads are not in the
 * child, and held no lock when it was made (they waited at the barrier).
 */

static int out_reserve(out_buf *buf, size_t need)
{
    if (buf->cap - buf->size >= need)
        return 0;
    size_t cap = buf->cap ? buf->cap : (1 << 20);
    while (cap - buf->size < need)
        cap *= 2;
    char *d = realloc(buf->data, cap);
    if (d == NULL)
        return -1;
    buf->data = d;
    buf->cap = cap;
    return 0;
}

/* an item: type u8, size u32, then the payload the caller packs (with a
 * binlog_pack_*) into the room returned; NULL and b->lost if memory ran out */
static void *item_begin(out_buf *b, size_t *left)
{
    if (out_reserve(b, ITEM_HEAD + BINLOG_RECORD_MAX) < 0) {
        b->lost = true;
        return NULL;
    }
    *left = BINLOG_RECORD_MAX;
    return b->data + b->size + ITEM_HEAD;
}

static void item_end(out_buf *b, uint8_t type, void *end)
{
    char *start = b->data + b->size;
    uint32_t size = (uint32_t)((char *)end - (start + ITEM_HEAD));
    void *p = start;
    size_t left = ITEM_HEAD;
    pack_char(&p, &left, type);
    pack_uint32_le(&p, &left, size);
    b->size += ITEM_HEAD + size;
}

/* to a total; on an overflow the summary is not written */
static void add_total(snap_out *out, dec_t *total, dec_t val)
{
    if (dec_add(total, *total, val) != DEC_OK)
        out->overflow = true;
}

/* a balance: its item, and to the totals of its asset */
static void put_balance(uint32_t user_id, const asset_t *asset, const balance_t *bal, void *arg)
{
    snap_out *out = arg;
    size_t left;
    void *p = item_begin(&out->buf, &left);
    if (p) {
        binlog_pack_balance(&p, &left, user_id, asset->id, bal);
        item_end(&out->buf, BINLOG_BALANCE, p);
    }
    asset_total *total = &out->totals[asset_index(asset)];
    add_total(out, &total->available, bal->available);
    add_total(out, &total->frozen, bal->frozen);
}

/* an order: its item, what it holds to the totals of that asset, and
 * what is left of it and what it holds to the totals of its market */
static void put_order(const order_t *order, void *arg)
{
    snap_out *out = arg;
    size_t left;
    void *p = item_begin(&out->buf, &left);
    if (p) {
        binlog_pack_order(&p, &left, order);
        item_end(&out->buf, BINLOG_ORDER, p);
    }
    market_total *book = &out->books[market_index(order->market)];
    const asset_t *held;
    if (order->side == MARKET_ORDER_SIDE_ASK) {
        held = order->market->stock;
        add_total(out, &book->ask_amount, order->left);
        add_total(out, &book->ask_frozen, order->frozen);
    } else {
        held = order->market->money;
        add_total(out, &book->bid_amount, order->left);
        add_total(out, &book->bid_frozen, order->frozen);
    }
    add_total(out, &out->totals[asset_index(held)].order_frozen, order->frozen);
}

static void put_funds(const funds_key *key, double time, void *arg)
{
    snap_out *out = arg;
    size_t left;
    void *p = item_begin(&out->buf, &left);
    if (p) {
        binlog_pack_funds(&p, &left, key, time);
        item_end(&out->buf, BINLOG_FUNDS, p);
    }
}

static int write_all(int fd, const char *data, size_t size)
{
    while (size > 0) {
        ssize_t n = write(fd, data, size);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        data += n;
        size -= (size_t)n;
    }
    return 0;
}

/* data into path, by way of tmp: a file that is there is whole. 0 or -1 */
static int write_file(const char *tmp, const char *path, const char *data, size_t size)
{
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    if (write_all(fd, data, size) < 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    if (fsync(fd) < 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, path) < 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* the whole snapshot of index into its file, and the totals into
 * out->totals; 0 or -1 */
static int write_snapshot(snap_out *out, uint64_t index, const char *name)
{
    out_buf *buf = &out->buf;
    if (out_reserve(buf, 64) < 0)
        return -1;
    memcpy(buf->data, SNAP_MAGIC, 8);
    buf->size = 8;
    void *cursor = buf->data + buf->size;
    size_t left = 8;
    pack_uint64_le(&cursor, &left, index);
    buf->size += 8;

    for (size_t i = 0; i < market_count(); i++) {
        size_t room;
        void *item = item_begin(buf, &room);
        if (item == NULL)
            return -1;
        binlog_pack_market(&item, &room, market_at(i));
        item_end(buf, BINLOG_MARKET, item);
    }
    /* a snapshot without some of the state would be taken for a whole one:
     * a walk that could not begin, or an item lost, and there is none */
    if (balance_walk(put_balance, out) < 0)
        return -1;
    if (order_walk(put_order, out) < 0)
        return -1;
    if (funds_walk(put_funds, out) < 0)
        return -1;
    if (buf->lost)
        return -1;
    size_t room;
    void *item = item_begin(buf, &room);
    if (item == NULL)
        return -1;
    binlog_pack_global(&item, &room);
    item_end(buf, BINLOG_GLOBAL, item);

    if (out_reserve(buf, 1 + 4) < 0)     /* the end mark, and the crc32 */
        return -1;
    buf->data[buf->size] = 0;     /* the end of the items */
    buf->size++;
    /* crc32_z, whose size is a size_t: a snapshot can be bigger than 4 GB */
    uint32_t crc = (uint32_t)crc32_z(0, (const Bytef *)buf->data, buf->size);
    cursor = buf->data + buf->size;
    left = 4;
    pack_uint32_le(&cursor, &left, crc);
    buf->size += 4;

    char tmp[1400], path[1400];
    snprintf(tmp, sizeof(tmp), "%s/%s.snap.tmp", snap_dir, name);
    snprintf(path, sizeof(path), "%s/%s.snap", snap_dir, name);
    return write_file(tmp, path, buf->data, buf->size);
}

/* does the frozen balance of every asset match what the orders hold? */
static bool frozen_matches(const asset_total *total)
{
    return dec_cmp(total->frozen, total->order_frozen) == 0;
}

/* an asset in the summary; -1 if available + frozen does not fit */
static int summary_asset(json_writer *w, const asset_t *asset, const asset_total *total)
{
    dec_t sum;
    if (dec_add(&sum, total->available, total->frozen) != DEC_OK)
        return -1;
    json_begin_obj(w);
    json_add_uint(w, "id", asset->id);
    json_add_str(w, "name", asset->name);
    json_add_str(w, "available", dec_str(total->available, false));
    json_add_str(w, "frozen", dec_str(total->frozen, false));
    json_add_str(w, "total", dec_str(sum, false));
    json_add_str(w, "order_frozen", dec_str(total->order_frozen, false));
    json_add_bool(w, "frozen_matches", frozen_matches(total));
    json_end_obj(w);
    return 0;
}

/* the best price of a side of the book, null if it is empty */
static void summary_best(json_writer *w, const char *key, const skiplist_t *side)
{
    skiplist_node *node = skiplist_first(side);
    if (node == NULL) {
        json_add_null(w, key);
        return;
    }
    const order_t *order = node->value;
    json_add_str(w, key, dec_str(order->price, false));
}

/* a market in the summary: its status, last price and book */
static void summary_market(json_writer *w, const market_t *market, const market_total *book)
{
    json_begin_obj(w);
    json_add_uint(w, "id", market->id);
    json_add_str(w, "name", market->name);
    if (market->status == MARKET_STATUS_NORMAL)
        json_add_str(w, "status", "normal");
    else
        json_add_str(w, "status", "suspended");
    json_add_str(w, "last", dec_str(market->last, false));
    json_add_uint(w, "asks", skiplist_len(market->asks));
    json_add_uint(w, "bids", skiplist_len(market->bids));
    summary_best(w, "best_ask", market->asks);
    summary_best(w, "best_bid", market->bids);
    json_add_str(w, "ask_amount", dec_str(book->ask_amount, false));
    json_add_str(w, "bid_amount", dec_str(book->bid_amount, false));
    json_add_str(w, "ask_frozen", dec_str(book->ask_frozen, false));
    json_add_str(w, "bid_frozen", dec_str(book->bid_frozen, false));
    json_end_obj(w);
}

/*
 * The summary of snapshot index, from the totals:
 *
 *   {"index": S, "time": ..., "users": ..., "orders": ...,
 *    "frozen_matches": true,
 *    "assets": [{"id": 1, "name": "BTC", "available": "...",
 *        "frozen": "...", "total": "...", "order_frozen": "...",
 *        "frozen_matches": true}, ...],
 *    "markets": [{"id": 1, "name": "BTCUSDT", "status": "normal",
 *        "last": "...", "asks": 100, "bids": 100, "best_ask": "...",
 *        "best_bid": "...", "ask_amount": "...", "bid_amount": "...",
 *        "ask_frozen": "...", "bid_frozen": "..."}, ...]}
 *
 * 0 or -1
 */
static int write_summary(const snap_out *out, uint64_t index, double snap_time, const char *name)
{
    bool all_match = true;
    for (size_t i = 0; i < asset_count(); i++) {
        if (!frozen_matches(&out->totals[i]))
            all_match = false;
    }

    json_writer w;
    json_writer_init(&w, JSON_WRITE_PRETTY);
    json_begin_obj(&w);
    json_add_uint(&w, "index", index);
    json_add_real(&w, "time", snap_time);
    json_add_uint(&w, "users", balance_user_count());
    json_add_uint(&w, "orders", order_count());
    json_add_bool(&w, "frozen_matches", all_match);
    json_add_arr(&w, "assets");
    for (size_t i = 0; i < asset_count(); i++) {
        if (summary_asset(&w, asset_at(i), &out->totals[i]) < 0) {
            json_writer_clear(&w);
            return -1;
        }
    }
    json_end_arr(&w);
    json_add_arr(&w, "markets");
    for (size_t i = 0; i < market_count(); i++)
        summary_market(&w, market_at(i), &out->books[i]);
    json_end_arr(&w);
    json_end_obj(&w);

    size_t size;
    const char *text = json_writer_data(&w, &size);
    if (text == NULL) {
        json_writer_clear(&w);
        return -1;
    }
    char tmp[1400], path[1400];
    snprintf(tmp, sizeof(tmp), "%s/%s.summary.json.tmp", snap_dir, name);
    snprintf(path, sizeof(path), "%s/%s.summary.json", snap_dir, name);
    int ret = write_file(tmp, path, text, size);
    json_writer_clear(&w);
    return ret;
}

/* all the child does, for the snapshot of index taken at snap_time, in
 * the files of name; its exit status, a CHILD_* */
static int child_run(uint64_t index, double snap_time, const char *name)
{
    snap_out out;
    memset(&out, 0, sizeof(out));
    out.totals = calloc(asset_count() + 1, sizeof(asset_total));     /* + 1: never calloc(0) */
    if (out.totals == NULL)
        return CHILD_FAILED;
    for (size_t i = 0; i < asset_count(); i++) {
        int prec = asset_at(i)->prec;
        dec_make(&out.totals[i].available, 0, prec);
        dec_make(&out.totals[i].frozen, 0, prec);
        dec_make(&out.totals[i].order_frozen, 0, prec);
    }
    out.books = calloc(market_count() + 1, sizeof(market_total));
    if (out.books == NULL)
        return CHILD_FAILED;
    for (size_t i = 0; i < market_count(); i++) {
        const market_t *market = market_at(i);
        dec_make(&out.books[i].ask_amount, 0, market->amount_prec);
        dec_make(&out.books[i].bid_amount, 0, market->amount_prec);
        dec_make(&out.books[i].ask_frozen, 0, market->stock->prec);
        dec_make(&out.books[i].bid_frozen, 0, market->money->prec);
    }

    if (write_snapshot(&out, index, name) < 0)
        return CHILD_FAILED;
    if (out.overflow)
        return CHILD_NO_SUMMARY;
    if (write_summary(&out, index, snap_time, name) < 0)
        return CHILD_NO_SUMMARY;
    for (size_t i = 0; i < asset_count(); i++) {
        if (!frozen_matches(&out.totals[i]))
            return CHILD_FROZEN_DIFF;
    }
    return CHILD_OK;
}

/*
 * The writers and the readers: the barrier, on a task of the main thread.
 */

uint64_t snapshot_barrier(void)
{
    pthread_barrier_wait(&arrived);
    pthread_barrier_wait(&released);
    return barrier_index;
}

/*
 * The main thread: taking a snapshot, reaping the child, removing old
 * snapshots.
 */

/* the name of a snapshot taken at time: YYYYMMDD-HHMMSS, in UTC */
static void snapshot_name(double time, char *name, size_t size)
{
    time_t seconds = (time_t)time;
    struct tm tm;
    gmtime_r(&seconds, &tm);
    strftime(name, size, "%Y%m%d-%H%M%S", &tm);
}

int snapshot_start(void)
{
    if (child > 0) {
        log_error("snapshot: one is being written, by process %d", (int)child);
        return -1;
    }
    /* the time of the loop: the same before the barrier as at the fork,
     * as it stands still in a callback */
    double snap_time = nw_loop_now();
    char name[SNAP_NAME_SIZE];
    snapshot_name(snap_time, name, sizeof(name));
    char path[1400];
    snprintf(path, sizeof(path), "%s/%s.snap", snap_dir, name);
    if (access(path, F_OK) == 0) {
        log_error("snapshot: %s is there already: one a second at most", path);
        return -1;
    }
    me_task t;
    memset(&t, 0, sizeof(t));
    t.type = TASK_SNAPSHOT;
    writer_post_all(&t);
    reader_post_all(&t);
    pthread_barrier_wait(&arrived);

    /* every writer and reader waits: the state is that of index. The
     * clock itself, not the loop's: in one callback that one stands still */
    double start = current_timestamp();
    uint64_t index = __atomic_load_n(&binlog_index, __ATOMIC_SEQ_CST);
    /* the child writes no log: the thread of nw_log does not go on in it */
    pid_t pid = fork();
    if (pid == 0)
        _exit(child_run(index, snap_time, name));
    /* the writers hand their records up to index to the binlog: the file
     * that follows starts at index + 1 (binlog_snapshot_flush) */
    barrier_index = index;
    pthread_barrier_wait(&released);

    if (pid < 0) {
        log_error("snapshot: fork: %s", strerror(errno));
        return -1;
    }
    child = pid;
    child_index = index;
    log_info("snapshot %"PRIu64" (%s): process %d writes it, the threads waited %.3f ms",
            index, name, (int)pid, (current_timestamp() - start) * 1000);
    return 0;
}

uint64_t snapshot_last(void)
{
    return last_index;
}

static int snap_compare(const void *a, const void *b)
{
    uint64_t x = ((const snap_file *)a)->index, y = ((const snap_file *)b)->index;
    return (x < y) - (x > y);   /* newest first */
}

/* the sequence number a snapshot file is of, from its head; 0 if the head
 * can't be read (a damaged file: a restore tries it last, and fails) */
static uint64_t read_snap_index(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        log_error("snapshot: open %s: %s", path, strerror(errno));
        return 0;
    }
    char head[16];
    ssize_t got = read(fd, head, sizeof(head));
    close(fd);
    if (got != (ssize_t)sizeof(head) || memcmp(head, SNAP_MAGIC, 8) != 0) {
        log_error("snapshot: %s has no head that can be read", path);
        return 0;
    }
    void *cursor = head + 8;
    size_t left = 8;
    uint64_t index;
    unpack_uint64_le(&cursor, &left, &index);
    return index;
}

/* the snapshots of the directory, newest first (by the sequence number of
 * their head), into *files (to be freed) and *count. -1 if they can't all
 * be listed */
static int list_snapshots(snap_file **files, size_t *count)
{
    *files = NULL;
    *count = 0;
    DIR *dir = opendir(snap_dir);
    if (dir == NULL) {
        log_error("snapshot: opendir %s: %s", snap_dir, strerror(errno));
        return -1;
    }
    size_t cap = 8;
    snap_file *list = malloc(cap * sizeof(snap_file));
    if (list == NULL) {
        closedir(dir);
        return -1;
    }
    for (;;) {
        struct dirent *ent = readdir(dir);
        if (ent == NULL)
            break;
        /* <name>.snap, not .snap.tmp nor a summary */
        size_t len = strlen(ent->d_name);
        if (len <= 5 || len - 5 >= SNAP_NAME_SIZE)
            continue;
        if (strcmp(ent->d_name + len - 5, ".snap") != 0)
            continue;
        if (*count == cap) {
            cap *= 2;
            snap_file *more = realloc(list, cap * sizeof(snap_file));
            if (more == NULL) {
                free(list);
                closedir(dir);
                *count = 0;
                return -1;
            }
            list = more;
        }
        snap_file *file = &list[*count];
        memcpy(file->name, ent->d_name, len - 5);
        file->name[len - 5] = '\0';
        snprintf(file->path, sizeof(file->path), "%s/%s", snap_dir, ent->d_name);
        file->index = read_snap_index(file->path);
        (*count)++;
    }
    closedir(dir);
    qsort(list, *count, sizeof(snap_file), snap_compare);
    *files = list;
    return 0;
}

/* keep the newest snapshot_keep, and the binlog they need */
static void clean_old_snapshots(void)
{
    size_t count;
    snap_file *files;
    if (list_snapshots(&files, &count) < 0)
        return;     /* none removed this time */
    for (size_t i = (size_t)settings.snapshot_keep; i < count; i++) {
        if (unlink(files[i].path) == 0)
            log_info("snapshot: %s removed", files[i].path);
        char summary[1400];
        snprintf(summary, sizeof(summary), "%s/%s.summary.json", snap_dir, files[i].name);
        unlink(summary);
    }
    size_t oldest = count < (size_t)settings.snapshot_keep ? count : (size_t)settings.snapshot_keep;
    if (oldest > 0)
        binlog_clean(files[oldest - 1].index);
    free(files);
}

static void on_reap(nw_timer *t, void *privdata)
{
    if (child <= 0)
        return;
    int status = 0;
    pid_t pid = waitpid(child, &status, WNOHANG);
    if (pid == 0)
        return;
    child = 0;
    int code = CHILD_FAILED;
    if (pid > 0 && WIFEXITED(status))
        code = WEXITSTATUS(status);
    switch (code) {
    case CHILD_OK:
        log_info("snapshot %"PRIu64" written, with its summary", child_index);
        break;
    case CHILD_NO_SUMMARY:
        log_error("snapshot %"PRIu64" written, but not its summary", child_index);
        break;
    case CHILD_FROZEN_DIFF:
        log_fatal("snapshot %"PRIu64" written; its summary: the frozen balances are not what the orders hold",
                child_index);
        break;
    default:
        log_fatal("snapshot %"PRIu64" failed, status %d", child_index, status);
        return;
    }
    last_index = child_index;
    clean_old_snapshots();
}

static void on_timer(nw_timer *t, void *privdata)
{
    snapshot_start();
}

/*
 * A restore, on the main thread at the start, before the other threads
 * run: the newest snapshot that can be read, then the binlog after it.
 */

/* 0 and the index if the file is a good snapshot and was applied, -1 if it
 * is damaged (nothing applied) */
static int load_file(const snap_file *file, uint64_t *index)
{
    int fd = open(file->path, O_RDONLY);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 8 + 8 + 1 + 4) {
        close(fd);
        return -1;
    }
    size_t size = (size_t)st.st_size;
    char *data = malloc(size);
    size_t got = 0;
    while (data && got < size) {
        ssize_t n = read(fd, data + got, size - got);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    if (data == NULL || got != size || memcmp(data, SNAP_MAGIC, 8) != 0) {
        free(data);
        return -1;
    }
    void *cursor = data + size - 4;
    size_t left = 4;
    uint32_t crc;
    unpack_uint32_le(&cursor, &left, &crc);
    if (crc32_z(0, (const Bytef *)data, size - 4) != crc) {
        log_error("snapshot: %s: checksum", file->path);
        free(data);
        return -1;
    }

    cursor = data + 8;
    left = size - 8 - 4;
    unpack_uint64_le(&cursor, &left, index);
    for (;;) {
        uint8_t type;
        uint32_t item;
        if (unpack_char(&cursor, &left, &type) < 0)
            break;
        if (type == 0) {
            free(data);
            return 0;
        }
        if (unpack_uint32_le(&cursor, &left, &item) < 0)
            break;
        if (item > left)
            break;
        if (binlog_apply(type, cursor, item) < 0) {
            log_error("snapshot: %s: an item of type %u can't be applied", file->path, type);
            break;
        }
        cursor = (char *)cursor + item;
        left -= item;
    }
    /* the checksum was right, so this is a bug: the state is half loaded */
    free(data);
    log_fatal("snapshot: %s can't be loaded", file->path);
    exit(EXIT_FAILURE);
}

int restore_state(void)
{
    snprintf(snap_dir, sizeof(snap_dir), "%s/snapshot", settings.data_dir);
    if (create_dir(snap_dir) < 0) {
        log_error("snapshot: can't create %s: %s", snap_dir, strerror(errno));
        return -1;
    }
    /* before the loop runs: the clock is read at each call */
    double start = nw_loop_monotonic();
    size_t count;
    snap_file *files;
    if (list_snapshots(&files, &count) < 0) {
        /* started from nothing, the state would be lost: better not start */
        log_fatal("snapshot: the files of %s can't be listed", snap_dir);
        return -1;
    }
    uint64_t index = 0;
    for (size_t i = 0; i < count; i++) {
        if (load_file(&files[i], &index) == 0) {
            log_info("snapshot: %s loaded", files[i].path);
            break;
        }
        log_error("snapshot: %s is damaged, trying an older one", files[i].path);
        index = 0;
    }
    free(files);
    last_index = index;

    int64_t n = binlog_replay(index);
    if (n < 0)
        return -1;
    log_info("restored: snapshot %"PRIu64", %"PRId64" binlog records after it, up to %"PRIu64
            ", %zu users, %zu orders, in %.3f s", index, n, binlog_index, balance_user_count(),
            order_count(), nw_loop_monotonic() - start);
    return 0;
}

/*
 * The main thread: start.
 */

int init_snapshot(void)
{
    unsigned n = (unsigned)(writer_count() + settings.reader_num + 1);
    if (pthread_barrier_init(&arrived, NULL, n) != 0)
        return -1;
    if (pthread_barrier_init(&released, NULL, n) != 0)
        return -1;
    nw_timer_set(&snapshot_timer, settings.snapshot_interval, true, on_timer, NULL);
    nw_timer_start(&snapshot_timer);
    nw_timer_set(&reap_timer, 1.0, true, on_reap, NULL);
    nw_timer_start(&reap_timer);
    return 0;
}
