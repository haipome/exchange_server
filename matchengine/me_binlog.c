/*
 * The binlog, see me_binlog.h and doc/matchengine_design.md, 9.
 *
 * A file is a run of segments, one for each write of the thread of the
 * binlog, which takes every round that is ready (write_rounds):
 *
 *   | size u32 | crc32 u32 | first u64 | last u64 | count u32 |
 *   | order id u64 | trade id u64 | balance id u64 | records |
 *
 * size counts the records, crc32 is the one of what follows it (first to
 * the records), and the records are the sequence numbers first to last,
 * count of them. The ids are the counters of order, trade and balance ids
 * when the segment was made (see segment_close), as high as any id given
 * by a request of the segment: a restore takes the highest, so that after
 * a crash no id is given twice. A record:
 *
 *   | size u32 | index u64 | type u8 | payload |
 *
 * size counts what follows it. The records of the files are the sequence
 * numbers 1, 2, 3 ... without a gap; a file is named by the number of its
 * first record, binlog/<20 digits>.bin.
 *
 * A segment holds whole requests only (see request_cut), and is applied
 * whole or not at all: after a crash the state is the one of a moment
 * between requests, never half of one (a frozen amount without its order,
 * one side of a trade).
 *
 * The replies of the writers and their output wait for the binlog: once a
 * segment is in the file (fdatasync'ed, with binlog_fsync), written_last
 * says how far, and the writers are told (writer_notify), see me_writer.h.
 *
 * The threads, and the part of this file each one runs:
 *
 *   any thread     buffers and the format of the records (packing is used
 *                  by the writers and by the snapshot, unpacking by a restore)
 *   the writers    records into a buffer of their own, request ends, and
 *                  the hand-over of the buffer at a flush or a snapshot
 *   the main one   a restore, before the other threads start; then start,
 *                  stop and the removal of old files
 *   the binlog's   the batches of the writers, cut, merged and written
 *
 * The writers and the thread of the binlog never share a buffer: a buffer
 * is handed over whole (a batch), and after that only its new owner
 * touches it. What else they share is read and written atomically:
 * binlog_index, written_last and broken; and the counters of ids, which
 * the thread of the binlog reads for the head of a segment.
 */

# define _GNU_SOURCE
# include <stdio.h>
# include <stdlib.h>
# include <string.h>
# include <pthread.h>
# include <errno.h>
# include <fcntl.h>
# include <unistd.h>
# include <dirent.h>
# include <inttypes.h>
# include <zlib.h>
# include <sys/stat.h>

# include "me_binlog.h"
# include "me_config.h"
# include "me_balance.h"
# include "me_order.h"
# include "me_market.h"
# include "me_funds.h"
# include "me_writer.h"
# include "me_message.h"
# include "nw_exe.h"
# include "ut_pack.h"
# include "nw_log.h"
# include "ut_misc.h"

# define RECORD_HEAD    4           /* the size field of a record, u32 */
# define RECORD_META    9           /* its sequence number u64 and type u8 */
# define RECORD_MAX     (RECORD_HEAD + RECORD_META + BINLOG_RECORD_MAX)
# define SEGMENT_CRC_AT 8           /* the crc32 is of what follows size and itself */
# define SEGMENT_HEAD   52          /* size, crc32, first, last, count, the three counters */
# define SEGMENT_MAX    (1u << 30)  /* a bigger size is damage */
# define BUF_INIT       (64 << 10)
# define BINLOG_SLOW_WRITE  0.1     /* seconds: a write (and fdatasync) slower than this is logged */
# define MAX_WRITERS    ME_WRITER_MAX   /* writer_count(), see me_config.h */

/* records, and where the requests among them end */
typedef struct binlog_buf {
    char   *data;
    size_t  size;
    size_t  cap;
    size_t *ends;           /* the offset after the last record of each request */
    size_t  nends;
    size_t  ends_cap;
} binlog_buf;

/* a file of the binlog */
typedef struct file_info {
    uint64_t start;         /* the sequence number of its first record */
    char     path[1400];
} file_info;

/* the records of a writer for a round, handed to the thread of the binlog */
typedef struct batch_task {
    int      writer;
    bool     final;
    bool     snapshot;      /* handed over at a snapshot: watermark is its sequence number */
    uint64_t watermark;
    binlog_buf *buf;
} batch_task;

typedef struct batch_node {
    batch_task task;
    struct batch_node *next;
} batch_node;

/* the counters of ids, as a segment carries them */
typedef struct id_counters {
    uint64_t order;
    uint64_t trade;
    uint64_t balance;
} id_counters;

/* a segment read from a file */
typedef struct segment_view {
    uint64_t first;
    uint64_t last;
    uint32_t count;
    id_counters ids;
    char    *records;
    size_t   records_size;
    size_t   size;          /* of the segment, head included */
} segment_view;

/* a record read from a segment */
typedef struct record_view {
    uint64_t index;
    uint8_t  type;
    void    *payload;
    size_t   payload_size;
    size_t   size;          /* of the record, head included */
} record_view;

/* a request a writer handed over, by the sequence numbers of its records */
typedef struct request_span {
    uint64_t first;
    uint64_t last;
    size_t   end;           /* the offset after its last record */
} request_span;

/* the requests of the records a writer has not in a file yet */
typedef struct request_list {
    request_span *items;
    size_t        count;
    size_t        cap;
} request_list;

/* a buffer of records in order, read from the front up to size */
typedef struct rec_reader {
    const char *data;
    size_t      size;
    size_t      pos;
    uint64_t    index;      /* of the record at pos, UINT64_MAX at the end */
    size_t      len;        /* of the record at pos, head included */
} rec_reader;

/*
 * Shared by the threads, read and written atomically.
 */

/* the last sequence number given: the writers take the next ones, see
 * me_binlog.h */
uint64_t binlog_index;

/* the last sequence number in a file: the thread of the binlog moves it,
 * the writers and the main thread read it (binlog_written) */
static uint64_t written_last;

/*
 * A record that can't be written (the disk, memory) leaves the binlog
 * broken: nothing more is written, so that the files stay a whole run of
 * records, from which a restart gets the state as it was then; and the
 * requests that change the state are refused (binlog_broken), as they
 * would be lost. The process is to be restarted. Set once, by the thread
 * of the binlog, or by a writer that has no memory for a record
 * (lose_record); read by any thread.
 */
static int broken;

/*
 * Each writer thread: its buffer and its number.
 */
static __thread binlog_buf *tl_buf;
static __thread int tl_writer = -1;

/*
 * Set by the main thread at the start, only read after that.
 */

/* records are kept from init_binlog on */
static bool active;

/* the directory of the files */
static char binlog_dir[1100];

/* the thread of the binlog, which the writers post their batches to */
static nw_exe *exe;

/*
 * The thread of the binlog only (the main thread sets them up before it
 * starts, and reads the counts after it stopped).
 */
static batch_node  **queue_head;    /* a queue of batches for every writer */
static batch_node  **queue_tail;
static binlog_buf   *pending;       /* for every writer: what it handed over and is not in a file yet */
static request_list *requests;      /* for every writer: the requests of its pending records */
static binlog_buf    out;           /* the segment of one write, to the file */
static uint64_t      written_count;
static int           write_fd = -1; /* the file being written */
static uint64_t      file_size;
static uint64_t      split_at;      /* a snapshot: a segment ends at this sequence number, 0 for none */
static bool          new_file;      /* the next segment starts a new file */


/*
 * Any thread: buffers, and the format of the records. Packing is used by
 * the writers and by the snapshot, unpacking by a restore.
 */

static int buf_reserve(binlog_buf *buf, size_t need)
{
    if (buf->cap - buf->size >= need)
        return 0;
    size_t cap = buf->cap ? buf->cap : BUF_INIT;
    while (cap - buf->size < need)
        cap *= 2;
    char *data = realloc(buf->data, cap);
    if (data == NULL)
        return -1;
    buf->data = data;
    buf->cap = cap;
    return 0;
}

/* 0, or -1 if memory ran out */
static int buf_append(binlog_buf *b, const char *data, size_t len)
{
    if (buf_reserve(b, len) < 0)
        return -1;
    memcpy(b->data + b->size, data, len);
    b->size += len;
    return 0;
}

/* a request of b ends at offset end: 0, or -1 if memory ran out */
static int buf_add_end(binlog_buf *buf, size_t end)
{
    if (buf->nends == buf->ends_cap) {
        size_t cap = buf->ends_cap ? buf->ends_cap * 2 : 256;
        size_t *more = realloc(buf->ends, cap * sizeof(size_t));
        if (more == NULL)
            return -1;
        buf->ends = more;
        buf->ends_cap = cap;
    }
    buf->ends[buf->nends] = end;
    buf->nends++;
    return 0;
}

/* the records of b since the last end of a request are a request: 0, or
 * -1 if memory ran out */
static int buf_end_request(binlog_buf *b)
{
    if (b->size == 0)
        return 0;
    if (b->nends > 0 && b->ends[b->nends - 1] == b->size)
        return 0;       /* no record since */
    return buf_add_end(b, b->size);
}

static void buf_free(binlog_buf *b)
{
    free(b->data);
    free(b->ends);
    memset(b, 0, sizeof(*b));
}

/* the sequence number of the record at rec, and its length */
static uint64_t record_index(const char *rec)
{
    void *p = (char *)rec + RECORD_HEAD;
    size_t left = 8;
    uint64_t index;
    unpack_uint64_le(&p, &left, &index);
    return index;
}

static size_t record_len(const char *rec)
{
    void *p = (char *)rec;
    size_t left = RECORD_HEAD;
    uint32_t body;
    unpack_uint32_le(&p, &left, &body);
    return RECORD_HEAD + body;
}

void binlog_pack_balance(void **p, size_t *left, uint32_t user_id, uint32_t asset_id, const balance_t *b)
{
    pack_uint32_le(p, left, user_id);
    pack_uint32_le(p, left, asset_id);
    pack_dec(p, left, b->available);
    pack_dec(p, left, b->frozen);
}

void binlog_pack_order(void **cursor, size_t *left, const order_t *order)
{
    pack_uint64_le(cursor, left, order->id);
    pack_uint32_le(cursor, left, order->market->id);
    pack_uint32_le(cursor, left, order->user_id);
    pack_uint32_le(cursor, left, order->side);
    pack_uint32_le(cursor, left, order->option);
    pack_double_le(cursor, left, order->create_time);
    pack_double_le(cursor, left, order->update_time);
    pack_dec(cursor, left, order->price);
    pack_dec(cursor, left, order->amount);
    pack_dec(cursor, left, order->left);
    pack_dec(cursor, left, order->frozen);
    pack_dec(cursor, left, order->filled_stock);
    pack_dec(cursor, left, order->filled_money);
    pack_dec(cursor, left, order->money_fee);
    pack_dec(cursor, left, order->stock_fee);
    pack_varstr(cursor, left, order->source, strlen(order->source));
}

/* an order as binlog_pack_order wrote it; market NULL if it is not configured */
static int unpack_order(void **cursor, size_t *left, order_t *order)
{
    const char *source;
    size_t source_len;
    uint32_t market_id;
    memset(order, 0, sizeof(*order));
    ERR_RET_LN(unpack_uint64_le(cursor, left, &order->id));
    ERR_RET_LN(unpack_uint32_le(cursor, left, &market_id));
    ERR_RET_LN(unpack_uint32_le(cursor, left, &order->user_id));
    ERR_RET_LN(unpack_uint32_le(cursor, left, &order->side));
    ERR_RET_LN(unpack_uint32_le(cursor, left, &order->option));
    ERR_RET_LN(unpack_double_le(cursor, left, &order->create_time));
    ERR_RET_LN(unpack_double_le(cursor, left, &order->update_time));
    ERR_RET_LN(unpack_dec(cursor, left, &order->price));
    ERR_RET_LN(unpack_dec(cursor, left, &order->amount));
    ERR_RET_LN(unpack_dec(cursor, left, &order->left));
    ERR_RET_LN(unpack_dec(cursor, left, &order->frozen));
    ERR_RET_LN(unpack_dec(cursor, left, &order->filled_stock));
    ERR_RET_LN(unpack_dec(cursor, left, &order->filled_money));
    ERR_RET_LN(unpack_dec(cursor, left, &order->money_fee));
    ERR_RET_LN(unpack_dec(cursor, left, &order->stock_fee));
    ERR_RET_LN(unpack_varstr(cursor, left, &source, &source_len));
    order->type = MARKET_ORDER_TYPE_LIMIT;     /* only limit orders are in a book */
    order->market = market_get_id(market_id);
    if (order->market == NULL)
        log_error("restore: market id %u is not in markets.json, order %"PRIu64" is dropped", market_id, order->id);
    sstrncpy(order->source, source, sizeof(order->source));
    return 0;
}

void binlog_pack_market(void **p, size_t *left, const market_t *m)
{
    pack_uint32_le(p, left, m->id);
    pack_uint32_le(p, left, m->status);
    pack_dec(p, left, m->last);
}

void binlog_pack_funds(void **p, size_t *left, const funds_key *key, double time)
{
    pack_uint32_le(p, left, key->user_id);
    pack_uint32_le(p, left, key->asset_id);
    pack_varstr(p, left, key->business, strlen(key->business));
    pack_uint64_le(p, left, key->business_id);
    pack_double_le(p, left, time);
}

void binlog_pack_global(void **p, size_t *left)
{
    pack_uint64_le(p, left, __atomic_load_n(&order_id_last, __ATOMIC_RELAXED));
    pack_uint64_le(p, left, __atomic_load_n(&trade_id_last, __ATOMIC_RELAXED));
    pack_uint64_le(p, left, __atomic_load_n(&balance_id_last, __ATOMIC_RELAXED));
}

/*
 * A record can't be written: the binlog is broken, see `broken`. The thread
 * of the binlog, or a writer.
 */
static void break_binlog(const char *why)
{
    if (__atomic_exchange_n(&broken, 1, __ATOMIC_SEQ_CST) != 0)
        return;
    log_fatal("binlog: %s: no more is written, requests that change the state are refused, "
            "restart the process", why);
    writer_notify();        /* what waits for the binlog is failed */
}

/*
 * The writer threads: records into a buffer of their own (tl_buf), the
 * end of each request, and the hand-over of the buffer to the thread of
 * the binlog at a flush or a snapshot. No lock: the buffer is the
 * writer's until it is handed over.
 */

/*
 * No memory for a record: what it tells is in no file, and nothing that
 * comes after it may be.
 *
 * It takes its sequence number all the same. The request in hand, and those
 * of other writers that see its change, wait for that number or a higher one
 * (defer_seal in me_writer.c), which is never written: they are failed.
 * Without it a request with no other record would wait for nothing, and be
 * told that it is done.
 *
 * What the thread of the binlog is writing now has nothing of this: the
 * batches it has go up to the last watermark of this writer, which it gave
 * before. The next batch of this writer comes after broken is set.
 */
static void lose_record(void)
{
    __atomic_add_fetch(&binlog_index, 1, __ATOMIC_SEQ_CST);
    break_binlog("out of memory for a record of a writer");
}

/* where the payload of a new record goes, and how much room it has; the
 * sequence number is given in record_end, so that it is taken last */
static void *record_begin(size_t *left)
{
    if (!active)
        return NULL;
    if (tl_buf == NULL) {
        log_fatal("bug: a binlog record from a thread that is not a writer");
        return NULL;
    }
    if (buf_reserve(tl_buf, RECORD_MAX) < 0) {
        lose_record();
        return NULL;
    }
    *left = BINLOG_RECORD_MAX;
    return tl_buf->data + tl_buf->size + RECORD_HEAD + RECORD_META;
}

static void record_end(uint8_t type, void *end)
{
    char *start = tl_buf->data + tl_buf->size;
    size_t body = (size_t)((char *)end - (start + RECORD_HEAD));
    uint64_t index = __atomic_add_fetch(&binlog_index, 1, __ATOMIC_SEQ_CST);
    void *p = start;
    size_t left = RECORD_HEAD + RECORD_META;
    pack_uint32_le(&p, &left, (uint32_t)body);
    pack_uint64_le(&p, &left, index);
    pack_char(&p, &left, type);
    tl_buf->size += RECORD_HEAD + body;
}

void binlog_balance(uint32_t user_id, uint32_t asset_id, const balance_t *b)
{
    size_t left;
    void *p = record_begin(&left);
    if (p == NULL)
        return;
    binlog_pack_balance(&p, &left, user_id, asset_id, b);
    record_end(BINLOG_BALANCE, p);
}

void binlog_order(const order_t *order)
{
    size_t left;
    void *p = record_begin(&left);
    if (p == NULL)
        return;
    binlog_pack_order(&p, &left, order);
    record_end(BINLOG_ORDER, p);
}

void binlog_order_del(const market_t *m, uint64_t order_id)
{
    size_t left;
    void *p = record_begin(&left);
    if (p == NULL)
        return;
    pack_uint32_le(&p, &left, m->id);
    pack_uint64_le(&p, &left, order_id);
    record_end(BINLOG_ORDER_DEL, p);
}

void binlog_market(const market_t *m)
{
    size_t left;
    void *p = record_begin(&left);
    if (p == NULL)
        return;
    binlog_pack_market(&p, &left, m);
    record_end(BINLOG_MARKET, p);
}

void binlog_funds(const funds_key *key, double time)
{
    size_t left;
    void *p = record_begin(&left);
    if (p == NULL)
        return;
    binlog_pack_funds(&p, &left, key, time);
    record_end(BINLOG_FUNDS, p);
}

int binlog_thread_init(int writer)
{
    tl_buf = calloc(1, sizeof(binlog_buf));
    if (tl_buf == NULL)
        return -1;
    if (buf_reserve(tl_buf, BUF_INIT) < 0) {
        free(tl_buf);
        tl_buf = NULL;
        return -1;
    }
    tl_writer = writer;
    return 0;
}

void binlog_thread_fini(void)
{
    if (tl_buf) {
        buf_free(tl_buf);
        free(tl_buf);
        tl_buf = NULL;
    }
}

void binlog_request_end(void)
{
    if (tl_buf == NULL)
        return;
    /* without the mark, the request is one with the next: a bigger whole */
    if (buf_end_request(tl_buf) < 0)
        log_fatal("out of memory: a request is joined to the next in the binlog");
}

/* hand the buffer of this writer to the binlog thread, and take a new one */
static void hand_over(bool final, bool snapshot, uint64_t watermark)
{
    batch_task task;
    task.writer = tl_writer;
    task.final = final;
    task.snapshot = snapshot;
    task.watermark = watermark;
    task.buf = tl_buf;

    /* nothing in it: the watermark alone goes, the buffer stays. A round
     * comes every binlog_flush_interval_ms ms while anything is unwritten,
     * often empty on a writer with little to do */
    if (tl_buf->size == 0) {
        task.buf = NULL;
        while (nw_exe_add(exe, &task, sizeof(task)) < 0)
            usleep(100);
        return;
    }

    /* a new buffer for what comes next; the final round goes without one, as
     * nothing comes after it */
    binlog_buf *fresh = calloc(1, sizeof(binlog_buf));
    if (fresh != NULL && buf_reserve(fresh, BUF_INIT) < 0) {
        free(fresh);
        fresh = NULL;
    }
    if (fresh == NULL && !final) {
        /* the records stay here for the next round. This one needs a batch of
         * every writer all the same, or the rounds of the writers part: none,
         * with the number before the first of these records as the watermark.
         * If it is a snapshot, the other writers say so */
        log_error("binlog: out of memory for a new buffer: the records of writer %d wait for the next round", tl_writer);
        task.buf = NULL;
        task.snapshot = false;
        task.watermark = record_index(tl_buf->data) - 1;
        while (nw_exe_add(exe, &task, sizeof(task)) < 0)
            usleep(100);
        return;
    }
    while (nw_exe_add(exe, &task, sizeof(task)) < 0)
        usleep(100);
    tl_buf = fresh;
}

void binlog_flush_round(bool final)
{
    if (tl_buf == NULL)
        return;
    /* the watermark: every number this thread gives from now on is above
     * it. The counters of ids need no record: the thread of the binlog puts
     * them in the head of each segment (segment_close) */
    uint64_t watermark = __atomic_load_n(&binlog_index, __ATOMIC_SEQ_CST);
    hand_over(final, false, watermark);
}

void binlog_snapshot_flush(uint64_t index)
{
    if (tl_buf == NULL)
        return;
    /* every record of this thread up to index is in its buffer: it waited
     * at the barrier, and has done nothing since */
    hand_over(false, true, index);
}

/*
 * A restore, on the main thread before the other threads start: the files,
 * read a segment at a time, and the records applied. Applying a record: a
 * function each kind, which reads its fields one by one. A field that
 * can't be read gives minus the line of it.
 */

static int apply_balance(void *p, size_t left)
{
    uint32_t user_id, asset_id;
    balance_t balance;
    ERR_RET_LN(unpack_uint32_le(&p, &left, &user_id));
    ERR_RET_LN(unpack_uint32_le(&p, &left, &asset_id));
    ERR_RET_LN(unpack_dec(&p, &left, &balance.available));
    ERR_RET_LN(unpack_dec(&p, &left, &balance.frozen));

    const asset_t *asset = asset_get_id(asset_id);
    if (asset == NULL) {
        log_error("restore: asset id %u is not in assets.json, a balance of user %u is dropped", asset_id, user_id);
        return 0;
    }
    balance_user u;
    if (balance_lock_write(&u, user_id) < 0)
        return -1;
    int ret = balance_set(&u, asset, &balance);
    balance_unlock(&u);
    return ret;
}

static int apply_order(void *p, size_t left)
{
    order_t o;
    ERR_RET(unpack_order(&p, &left, &o));
    if (o.market == NULL)
        return 0;       /* its market is gone: said by unpack_order */
    return order_restore(&o);
}

static int apply_order_del(void *p, size_t left)
{
    uint32_t market_id;
    uint64_t id;
    ERR_RET_LN(unpack_uint32_le(&p, &left, &market_id));
    ERR_RET_LN(unpack_uint64_le(&p, &left, &id));

    market_t *m = market_get_id(market_id);
    if (m == NULL)
        return 0;
    return order_restore_delete(m, id);
}

static int apply_market(void *p, size_t left)
{
    uint32_t market_id, status;
    dec_t last;
    ERR_RET_LN(unpack_uint32_le(&p, &left, &market_id));
    ERR_RET_LN(unpack_uint32_le(&p, &left, &status));
    ERR_RET_LN(unpack_dec(&p, &left, &last));

    return market_restore(market_id, status, last);
}

static int apply_funds(void *p, size_t left)
{
    uint32_t user_id, asset_id;
    const char *business;
    uint64_t business_id;
    double time;
    ERR_RET_LN(unpack_uint32_le(&p, &left, &user_id));
    ERR_RET_LN(unpack_uint32_le(&p, &left, &asset_id));
    ERR_RET_LN(unpack_varstr(&p, &left, &business, NULL));
    ERR_RET_LN(unpack_uint64_le(&p, &left, &business_id));
    ERR_RET_LN(unpack_double_le(&p, &left, &time));

    funds_key key;
    funds_key_make(&key, user_id, asset_id, business, business_id);
    return funds_restore(&key, time);
}

/* the counters of ids no lower than these: a restore, before the other
 * threads start */
static void raise_counters(const id_counters *ids)
{
    if (ids->order > order_id_last)
        order_id_last = ids->order;
    if (ids->trade > trade_id_last)
        trade_id_last = ids->trade;
    if (ids->balance > balance_id_last)
        balance_id_last = ids->balance;
}

static int apply_global(void *p, size_t left)
{
    id_counters ids;
    ERR_RET_LN(unpack_uint64_le(&p, &left, &ids.order));
    ERR_RET_LN(unpack_uint64_le(&p, &left, &ids.trade));
    ERR_RET_LN(unpack_uint64_le(&p, &left, &ids.balance));
    raise_counters(&ids);
    return 0;
}

int binlog_apply(uint8_t type, void *payload, size_t left)
{
    switch (type) {
    case BINLOG_BALANCE:
        return apply_balance(payload, left);
    case BINLOG_ORDER:
        return apply_order(payload, left);
    case BINLOG_ORDER_DEL:
        return apply_order_del(payload, left);
    case BINLOG_MARKET:
        return apply_market(payload, left);
    case BINLOG_FUNDS:
        return apply_funds(payload, left);
    case BINLOG_GLOBAL:
        return apply_global(payload, left);
    default:
        return -1;
    }
}

static int file_compare(const void *a, const void *b)
{
    uint64_t x = ((const file_info *)a)->start, y = ((const file_info *)b)->start;
    return (x > y) - (x < y);
}

/* the files of the directory, by their first sequence number, into
 * *files (to be freed) and *count. -1 if they can't all be listed: a list
 * with some missing is not to be read */
static int list_files(file_info **files, size_t *count)
{
    *files = NULL;
    *count = 0;
    DIR *dir = opendir(binlog_dir);
    if (dir == NULL) {
        log_error("binlog: opendir %s: %s", binlog_dir, strerror(errno));
        return -1;
    }
    size_t cap = 16;
    file_info *list = malloc(cap * sizeof(file_info));
    if (list == NULL) {
        closedir(dir);
        return -1;
    }
    for (;;) {
        struct dirent *ent = readdir(dir);
        if (ent == NULL)
            break;
        uint64_t start;
        char tail[8];
        if (sscanf(ent->d_name, "%20"SCNu64"%7s", &start, tail) != 2)
            continue;
        if (strcmp(tail, ".bin") != 0)
            continue;
        if (*count == cap) {
            cap *= 2;
            file_info *more = realloc(list, cap * sizeof(file_info));
            if (more == NULL) {
                free(list);
                closedir(dir);
                *count = 0;
                return -1;
            }
            list = more;
        }
        list[*count].start = start;
        snprintf(list[*count].path, sizeof(list[*count].path), "%s/%s", binlog_dir, ent->d_name);
        (*count)++;
    }
    closedir(dir);
    qsort(list, *count, sizeof(file_info), file_compare);
    *files = list;
    return 0;
}

/* n bytes at off of a file: how many there were, or -1 (logged) */
static ssize_t read_at(int fd, const char *path, char *buf, size_t n, off_t off)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, buf + got, n - got, off + (off_t)got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            log_error("binlog: read %s: %s", path, strerror(errno));
            return -1;
        }
        if (r == 0)
            break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

/*
 * The segment at pos of a file of size bytes, read into buf: 0; 1 if it is
 * cut short or damaged, *why says how; -1 if the file can't be read
 * (logged). A read that fails is an error, never a file shorter than it is
 */
static int read_segment(int fd, const char *path, size_t size, size_t pos, binlog_buf *buf,
        segment_view *seg, const char **why)
{
    if (size - pos < SEGMENT_HEAD) {
        *why = "cut short";
        return 1;
    }
    buf->size = 0;
    if (buf_reserve(buf, SEGMENT_HEAD) < 0) {
        log_error("binlog: out of memory for a segment of %s", path);
        return -1;
    }
    ssize_t got = read_at(fd, path, buf->data, SEGMENT_HEAD, (off_t)pos);
    if (got < 0)
        return -1;
    if (got < SEGMENT_HEAD) {
        log_error("binlog: read %s: it got shorter", path);
        return -1;
    }

    void *p = buf->data;
    size_t left = SEGMENT_HEAD;
    uint32_t records_size;
    uint32_t crc;
    unpack_uint32_le(&p, &left, &records_size);
    unpack_uint32_le(&p, &left, &crc);
    unpack_uint64_le(&p, &left, &seg->first);
    unpack_uint64_le(&p, &left, &seg->last);
    unpack_uint32_le(&p, &left, &seg->count);
    unpack_uint64_le(&p, &left, &seg->ids.order);
    unpack_uint64_le(&p, &left, &seg->ids.trade);
    unpack_uint64_le(&p, &left, &seg->ids.balance);
    if (records_size > SEGMENT_MAX) {
        *why = "a damaged size";
        return 1;
    }
    if (records_size > size - pos - SEGMENT_HEAD) {
        *why = "cut short";
        return 1;
    }

    if (buf_reserve(buf, SEGMENT_HEAD + (size_t)records_size) < 0) {
        log_error("binlog: out of memory for a segment of %s, %u bytes", path, records_size);
        return -1;
    }
    got = read_at(fd, path, buf->data + SEGMENT_HEAD, records_size, (off_t)(pos + SEGMENT_HEAD));
    if (got < 0)
        return -1;
    if ((size_t)got < records_size) {
        log_error("binlog: read %s: it got shorter", path);
        return -1;
    }
    size_t covered = SEGMENT_HEAD - SEGMENT_CRC_AT + (size_t)records_size;
    if (crc32_z(0, (const Bytef *)buf->data + SEGMENT_CRC_AT, covered) != crc) {
        *why = "checksum";
        return 1;
    }
    seg->records = buf->data + SEGMENT_HEAD;
    seg->records_size = records_size;
    seg->size = SEGMENT_HEAD + (size_t)records_size;
    return 0;
}

/* the record at pos of the records of a segment: 0, or -1 if it does not
 * fit in them */
static int read_record(const segment_view *s, size_t pos, record_view *rec)
{
    void *cursor = s->records + pos;
    size_t left = s->records_size - pos;
    uint32_t body;
    if (unpack_uint32_le(&cursor, &left, &body) < 0)
        return -1;
    if (body < RECORD_META)
        return -1;
    if (body > left)
        return -1;
    size_t rest = body;
    unpack_uint64_le(&cursor, &rest, &rec->index);
    unpack_char(&cursor, &rest, &rec->type);
    rec->payload = cursor;
    rec->payload_size = rest;
    rec->size = RECORD_HEAD + body;
    return 0;
}

/*
 * Apply the records of a segment above from; *last is the last sequence
 * number so far. The number applied, or -1 (logged): the checksum of the
 * segment was right, so a record that does not fit is damage it missed,
 * or a bug, and nothing after it can be trusted.
 */
static int64_t apply_segment(const file_info *file, const segment_view *seg, uint64_t from, uint64_t *last)
{
    if (seg->first != *last + 1) {
        log_error("binlog: %s: segment %"PRIu64" after %"PRIu64": a gap", file->path, seg->first, *last);
        return -1;
    }
    int64_t applied = 0;
    uint32_t seen = 0;
    size_t pos = 0;
    while (pos < seg->records_size) {
        record_view rec;
        if (read_record(seg, pos, &rec) < 0) {
            log_error("binlog: %s: segment %"PRIu64": a record at byte %zu does not fit", file->path, seg->first, pos);
            return -1;
        }
        if (rec.index != *last + 1) {
            log_error("binlog: %s: record %"PRIu64" after %"PRIu64": a gap", file->path, rec.index, *last);
            return -1;
        }
        *last = rec.index;
        if (rec.index > from) {
            if (binlog_apply(rec.type, rec.payload, rec.payload_size) < 0) {
                log_error("binlog: %s: record %"PRIu64" of type %u can't be applied", file->path, rec.index, rec.type);
                return -1;
            }
            applied++;
        }
        seen++;
        pos += rec.size;
    }
    if (seen != seg->count) {
        log_error("binlog: %s: segment %"PRIu64" has %u records, not %u", file->path, seg->first, seen, seg->count);
        return -1;
    }
    if (*last != seg->last) {
        log_error("binlog: %s: segment %"PRIu64" ends at %"PRIu64", not %"PRIu64, file->path, seg->first, *last, seg->last);
        return -1;
    }
    raise_counters(&seg->ids);
    return applied;
}

/*
 * Read a file: apply the records above `from`, a segment at a time. *last
 * is the last sequence number seen so far (to check there is no gap).
 * Returns the records applied, or -1; a segment cut short or damaged at
 * the end of the last file is cut off the file, anywhere else it is an
 * error.
 */
static int64_t replay_file(const file_info *file, bool is_last, uint64_t from, uint64_t *last)
{
    int64_t result = -1;
    int64_t applied = 0;
    binlog_buf buf;
    memset(&buf, 0, sizeof(buf));
    size_t pos = 0;
    const char *bad = NULL;     /* why the segment at pos can't be read */
    int fd = open(file->path, O_RDWR);
    if (fd < 0) {
        log_error("binlog: open %s: %s", file->path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        log_error("binlog: stat %s: %s", file->path, strerror(errno));
        goto done;
    }
    size_t size = (size_t)st.st_size;

    while (pos < size) {
        segment_view s;
        int ret = read_segment(fd, file->path, size, pos, &buf, &s, &bad);
        if (ret < 0)
            goto done;
        if (ret > 0)
            break;
        int64_t n = apply_segment(file, &s, from, last);
        if (n < 0)
            goto done;
        applied += n;
        pos += s.size;
    }

    if (bad != NULL) {
        if (!is_last) {
            log_error("binlog: %s: %s at byte %zu, and files follow it", file->path, bad, pos);
            goto done;
        }
        log_error("binlog: %s: %s at byte %zu, the end of the file is cut off", file->path, bad, pos);
        if (ftruncate(fd, (off_t)pos) < 0) {
            log_error("binlog: ftruncate %s: %s", file->path, strerror(errno));
            goto done;
        }
    }
    result = applied;

done:
    buf_free(&buf);
    close(fd);
    return result;
}

int64_t binlog_replay(uint64_t from)
{
    snprintf(binlog_dir, sizeof(binlog_dir), "%s/binlog", settings.data_dir);
    if (create_dir(binlog_dir) < 0) {
        log_error("binlog: can't create %s: %s", binlog_dir, strerror(errno));
        return -1;
    }
    size_t count;
    file_info *files;
    if (list_files(&files, &count) < 0) {
        log_fatal("binlog: the files of %s can't be listed", binlog_dir);
        return -1;
    }
    if (count == 0) {
        free(files);
        binlog_index = from;
        return 0;
    }

    /* the first file to read: the last one that starts at or before from + 1 */
    size_t first_file = 0;
    for (size_t i = 0; i < count; i++) {
        if (files[i].start <= from + 1)
            first_file = i;
    }
    if (count > 0 && files[first_file].start > from + 1) {
        log_error("binlog: the records after %"PRIu64" (the snapshot) are missing: the first file starts at %"PRIu64,
                from, files[first_file].start);
        free(files);
        return -1;
    }

    /* every record follows the one before, from the first of the first
     * file on, across the files */
    uint64_t last = files[first_file].start - 1;
    int64_t applied = 0;
    for (size_t i = first_file; i < count; i++) {
        if (files[i].start != last + 1) {
            log_error("binlog: %s starts at %"PRIu64", after %"PRIu64": a gap", files[i].path, files[i].start, last);
            free(files);
            return -1;
        }
        int64_t n = replay_file(&files[i], i + 1 == count, from, &last);
        if (n < 0) {
            free(files);
            return -1;
        }
        applied += n;
    }
    free(files);
    binlog_index = last > from ? last : from;
    return applied;
}

/*
 * The thread of the binlog: the batches of the writers, taken a round at a
 * time, cut where no request is cut, merged and written.
 */

static int open_file(uint64_t start)
{
    char path[1400];
    snprintf(path, sizeof(path), "%s/%020"PRIu64".bin", binlog_dir, start);
    int new_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (new_fd < 0) {
        log_fatal("binlog: open %s: %s", path, strerror(errno));
        return -1;
    }
    /* its size: a torn write is cut back to it, so it must be right */
    struct stat st;
    if (fstat(new_fd, &st) < 0) {
        log_fatal("binlog: stat %s: %s", path, strerror(errno));
        close(new_fd);
        return -1;
    }
    file_size = (uint64_t)st.st_size;
    if (write_fd >= 0)
        close(write_fd);
    write_fd = new_fd;
    log_info("binlog: writing %s, %"PRIu64" bytes in it", path, file_size);
    return 0;
}

/* what out holds to the file: 0, or -1 if it is not there */
static int write_out(void)
{
    if (binlog_broken()) {
        out.size = 0;
        return -1;
    }
    if (out.size == 0)
        return 0;
    if (file_size >= settings.binlog_file_size || new_file) {
        /* a new file, named by the first record of this segment */
        uint64_t first;
        void *p = out.data + SEGMENT_CRC_AT;    /* first comes right after size and crc32 */
        size_t left = 8;
        unpack_uint64_le(&p, &left, &first);
        if (open_file(first) < 0) {
            break_binlog("a new file can't be opened");
            out.size = 0;
            return -1;
        }
        new_file = false;
    }
    /* the clock itself, not the loop's: in one callback that one stands still */
    double start = current_timestamp();
    size_t size = out.size;
    size_t done = 0;
    while (done < out.size) {
        ssize_t written = write(write_fd, out.data + done, out.size - done);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            char why[300];
            snprintf(why, sizeof(why), "write: %s", strerror(errno));
            /* part of the segment is in the file: cut it off, a torn
             * segment there would stop the next start */
            if (done > 0) {
                if (ftruncate(write_fd, (off_t)file_size) < 0)
                    log_fatal("binlog: ftruncate: %s, the file ends with a torn segment", strerror(errno));
            }
            break_binlog(why);
            out.size = 0;
            return -1;
        }
        done += (size_t)written;
    }
    file_size += out.size;
    out.size = 0;
    /* replies go once this returns 0: with binlog_fsync, only once the
     * disk has it */
    if (settings.binlog_fsync) {
        if (fdatasync(write_fd) < 0) {
            char why[300];
            snprintf(why, sizeof(why), "fdatasync: %s", strerror(errno));
            break_binlog(why);
            return -1;
        }
    }
    /* replies wait for this: a slow disk is seen in the latency */
    double took = current_timestamp() - start;
    if (took > BINLOG_SLOW_WRITE)
        log_warn("binlog: a write of %zu bytes took %.1f ms", size, took * 1000);
    return 0;
}

static void reader_peek(rec_reader *r)
{
    if (r->pos + RECORD_HEAD + RECORD_META > r->size) {
        r->index = UINT64_MAX;
        return;
    }
    const char *rec = r->data + r->pos;
    r->index = record_index(rec);
    r->len = record_len(rec);
}

static void reader_init(rec_reader *r, const char *data, size_t size)
{
    r->data = data;
    r->size = size;
    r->pos = 0;
    reader_peek(r);
}

/* the reader of the lowest record, or NULL when all are at their end */
static rec_reader *lowest_reader(rec_reader *readers, int count)
{
    rec_reader *lowest = NULL;
    for (int i = 0; i < count; i++) {
        rec_reader *r = &readers[i];
        if (r->index == UINT64_MAX)
            continue;
        if (lowest == NULL || r->index < lowest->index)
            lowest = r;
    }
    return lowest;
}

/*
 * The first batch of every writer, off its queue. *watermark is the lowest
 * of theirs: every record up to it is there, in the batches or in what
 * the writers handed over before. If one batch is the final (every writer
 * has stopped), it is UINT64_MAX: all of it. A batch of a snapshot sets
 * split_at, where the segment is to end (write_segment).
 */
static void take_batches(batch_node **nodes, uint64_t *watermark)
{
    uint64_t lowest = UINT64_MAX;
    bool final = false;
    for (int i = 0; i < writer_count(); i++) {
        batch_node *node = queue_head[i];
        queue_head[i] = node->next;
        if (queue_head[i] == NULL)
            queue_tail[i] = NULL;
        if (node->task.watermark < lowest)
            lowest = node->task.watermark;
        if (node->task.final)
            final = true;
        if (node->task.snapshot)
            split_at = node->task.watermark;
        nodes[i] = node;
    }
    if (final)
        lowest = UINT64_MAX;
    *watermark = lowest;
}

static void free_batches(batch_node **nodes)
{
    for (int i = 0; i < writer_count(); i++) {
        if (nodes[i]->task.buf) {
            buf_free(nodes[i]->task.buf);
            free(nodes[i]->task.buf);
        }
        free(nodes[i]);
    }
}

/* a batch of a writer after what it handed over before and is not
 * written yet (kept, its pending): 0, or -1 if memory ran out */
static int absorb_batch(binlog_buf *kept, binlog_buf *batch)
{
    if (batch == NULL)
        return 0;           /* the writer had nothing: its watermark alone */
    /* a writer hands its batch over between two requests: the records
     * after the last end are a request too */
    if (buf_end_request(batch) < 0)
        return -1;
    if (kept->size == 0) {
        /* taken as it is */
        buf_free(kept);
        *kept = *batch;
        memset(batch, 0, sizeof(*batch));
        return 0;
    }
    size_t base = kept->size;
    if (buf_append(kept, batch->data, batch->size) < 0)
        return -1;
    for (size_t k = 0; k < batch->nends; k++) {
        if (buf_add_end(kept, base + batch->ends[k]) < 0)
            return -1;
    }
    return 0;
}

/* the requests of the records of b, with the sequence numbers of the first
 * and the last record of each: 0, or -1 if memory ran out */
static int list_requests(const binlog_buf *buf, request_list *list)
{
    list->count = 0;
    size_t start = 0;
    for (size_t k = 0; k < buf->nends; k++) {
        size_t end = buf->ends[k];
        if (list->count == list->cap) {
            size_t cap = list->cap ? list->cap * 2 : 256;
            request_span *more = realloc(list->items, cap * sizeof(request_span));
            if (more == NULL)
                return -1;
            list->items = more;
            list->cap = cap;
        }
        /* the last record is the one that ends at end */
        size_t pos = start;
        size_t len = record_len(buf->data + pos);
        while (pos + len < end) {
            pos += len;
            len = record_len(buf->data + pos);
        }
        request_span *r = &list->items[list->count];
        r->first = record_index(buf->data + start);
        r->last = record_index(buf->data + pos);
        r->end = end;
        list->count++;
        start = end;
    }
    return 0;
}

/* the request of list with a record at or below x and one above it, or
 * NULL. The requests of a writer are in order, one after the other */
static const request_span *straddling(const request_list *list, uint64_t cut)
{
    /* how many start at or below x */
    size_t lo = 0;
    size_t hi = list->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (list->items[mid].first <= cut)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        return NULL;
    const request_span *r = &list->items[lo - 1];
    if (r->last > cut)
        return r;
    return NULL;
}

/*
 * Where a round is cut: the highest x <= watermark that cuts no request,
 * so that the records up to it are whole requests. The watermark of one
 * writer may fall in a request of another; x goes back to before that
 * request, and again, until no request is cut.
 */
static uint64_t request_cut(uint64_t watermark)
{
    uint64_t cut = watermark;
    bool moved = true;
    while (moved) {
        moved = false;
        for (int i = 0; i < writer_count(); i++) {
            const request_span *r = straddling(&requests[i], cut);
            if (r == NULL)
                continue;
            cut = r->first - 1;
            moved = true;
        }
    }
    return cut;
}

/* the bytes of the records of a writer that are whole requests up to x */
static size_t prefix_upto(const request_list *list, uint64_t x)
{
    size_t end = 0;
    for (size_t k = 0; k < list->count; k++) {
        if (list->items[k].last > x)
            break;
        end = list->items[k].end;
    }
    return end;
}

/*
 * The records of every writer up to its prefix, merged into one order, to
 * the segment in out. *last and *count say what went in.
 */
static void merge_prefixes(const size_t *prefix, uint64_t *last, uint64_t *count)
{
    rec_reader readers[MAX_WRITERS];
    for (int i = 0; i < writer_count(); i++)
        reader_init(&readers[i], pending[i].data, prefix[i]);
    for (;;) {
        rec_reader *reader = lowest_reader(readers, writer_count());
        if (reader == NULL)
            break;
        if (reader->index != *last + 1)
            log_fatal("bug: binlog record %"PRIu64" after %"PRIu64, reader->index, *last);
        if (buf_append(&out, reader->data + reader->pos, reader->len) < 0) {
            break_binlog("out of memory for the records of a round");
            return;
        }
        *last = reader->index;
        (*count)++;
        reader->pos += reader->len;
        reader_peek(reader);
    }
}

/* the records of a writer up to prefix are in out: away */
static void drop_prefix(binlog_buf *buf, size_t prefix)
{
    if (prefix == 0)
        return;
    memmove(buf->data, buf->data + prefix, buf->size - prefix);
    buf->size -= prefix;
    size_t kept = 0;
    for (size_t k = 0; k < buf->nends; k++) {
        if (buf->ends[k] <= prefix)
            continue;
        buf->ends[kept] = buf->ends[k] - prefix;
        kept++;
    }
    buf->nends = kept;
}

/*
 * The head of the segment in out, with its crc32. The counters of ids are read now, after
 * the batches of its records were taken (take_batches): a request gave its
 * ids before its writer handed its records over, so they are no higher
 * than what is read here. In the head, the counters go to the file with
 * the records of the requests that gave the ids, or not at all; and the
 * replies and the output of those requests, with these ids, go only once
 * the segment is in the file.
 */
static void segment_close(uint64_t first, uint64_t last, uint64_t count)
{
    void *p = out.data;
    size_t left = SEGMENT_HEAD;
    pack_uint32_le(&p, &left, (uint32_t)(out.size - SEGMENT_HEAD));
    pack_uint32_le(&p, &left, 0);
    pack_uint64_le(&p, &left, first);
    pack_uint64_le(&p, &left, last);
    pack_uint32_le(&p, &left, (uint32_t)count);
    pack_uint64_le(&p, &left, __atomic_load_n(&order_id_last, __ATOMIC_ACQUIRE));
    pack_uint64_le(&p, &left, __atomic_load_n(&trade_id_last, __ATOMIC_ACQUIRE));
    pack_uint64_le(&p, &left, __atomic_load_n(&balance_id_last, __ATOMIC_ACQUIRE));
    uint32_t crc = (uint32_t)crc32_z(0, (const Bytef *)out.data + SEGMENT_CRC_AT, out.size - SEGMENT_CRC_AT);
    p = out.data + 4;
    left = 4;
    pack_uint32_le(&p, &left, crc);
}

/* the records up to last are in the files: if a snapshot was at last, the
 * next segment starts a new file, the first after the snapshot */
static void split_after_snapshot(uint64_t last)
{
    if (split_at == 0)
        return;
    if (last < split_at)
        return;
    new_file = true;
    split_at = 0;
}

/* every writer has handed over a batch of the next round */
static bool round_ready(void)
{
    for (int i = 0; i < writer_count(); i++) {
        if (queue_head[i] == NULL)
            return false;
    }
    return true;
}

/* the batches of the next round into pending; its watermark */
static uint64_t absorb_round(void)
{
    batch_node *nodes[MAX_WRITERS];
    uint64_t watermark;
    take_batches(nodes, &watermark);
    for (int i = 0; i < writer_count(); i++) {
        if (absorb_batch(&pending[i], nodes[i]->task.buf) < 0)
            break_binlog("out of memory for the records of a round");
    }
    free_batches(nodes);
    return watermark;
}

/*
 * One segment: the records of the writers up to the cut, merged and
 * written. The cut is the watermark, gone back so that it cuts no request,
 * and no further than a snapshot. true if it ended at a snapshot: there
 * may be more to write past it, into the new file.
 */
static bool write_segment(uint64_t watermark)
{
    if (binlog_broken()) {
        /* nothing more goes to the files */
        for (int i = 0; i < writer_count(); i++)
            buf_free(&pending[i]);
        return false;
    }
    for (int i = 0; i < writer_count(); i++) {
        if (list_requests(&pending[i], &requests[i]) < 0) {
            break_binlog("out of memory for the requests of a round");
            return false;
        }
    }
    uint64_t cut = request_cut(watermark);
    /* a snapshot: no segment goes past its sequence number, a cut of no
     * request (every writer was between two requests at the barrier) */
    bool at_snapshot = false;
    if (split_at > written_last && cut > split_at) {
        cut = split_at;
        at_snapshot = true;
    }
    size_t prefix[MAX_WRITERS];
    for (int i = 0; i < writer_count(); i++)
        prefix[i] = prefix_upto(&requests[i], cut);

    out.size = 0;
    if (buf_reserve(&out, SEGMENT_HEAD) < 0) {
        break_binlog("out of memory for the segment of a round");
        return false;
    }
    out.size = SEGMENT_HEAD;
    /* the last record in out is counted written once it is in the file */
    uint64_t first = written_last + 1;
    uint64_t last = written_last;
    uint64_t count = 0;
    merge_prefixes(prefix, &last, &count);
    for (int i = 0; i < writer_count(); i++)
        drop_prefix(&pending[i], prefix[i]);
    if (count > 0) {
        segment_close(first, last, count);
        log_trace("binlog: segment %"PRIu64" to %"PRIu64", %"PRIu64" records, %zu bytes%s", first, last, count,
                out.size, at_snapshot ? ", ends at the snapshot" : "");
        if (write_out() == 0) {
            /* the replies and the output of the requests up to last may go */
            __atomic_store_n(&written_last, last, __ATOMIC_RELEASE);
            written_count += count;
            writer_notify();
        }
    }
    out.size = 0;
    split_after_snapshot(last);
    /* again only after a write that moved on: never round in circles */
    return at_snapshot && count > 0 && !binlog_broken();
}

/*
 * A round: a batch of every writer. What each writer handed over is in
 * order, whole requests. The rounds that are ready are taken together; the
 * cut is the watermark of the last of them, gone back so that it cuts no
 * request; the records up to it are merged into one segment and written,
 * the rest waits for the next write.
 *
 * So the rounds that are ready make one segment: one write (and one
 * fdatasync) for all of them. While a write takes its time, the rounds
 * that come meanwhile wait in the queues, and go together the next time:
 * the slower the disk, the more a write carries (group commit).
 */
static void write_rounds(void)
{
    uint64_t watermark = 0;
    while (round_ready())
        watermark = absorb_round();

    /* a segment ends at a snapshot: what is ready past it goes at once,
     * into the new file, not with the next rounds, of which the final one
     * has none */
    while (write_segment(watermark))
        ;
}

static int on_thread_start(nw_exe *e)
{
    pthread_setname_np(pthread_self(), "me_binlog");
    log_info("binlog: thread started, the last record written is %"PRIu64, written_last);
    return 0;
}

static void on_task(nw_exe *e, void *data, size_t size)
{
    batch_node *node = malloc(sizeof(batch_node));
    if (node == NULL) {
        batch_task *task = data;
        break_binlog("out of memory for a batch");
        if (task->buf) {
            buf_free(task->buf);
            free(task->buf);
        }
        return;
    }
    node->task = *(batch_task *)data;
    node->next = NULL;
    int w = node->task.writer;
    if (queue_tail[w])
        queue_tail[w]->next = node;
    else
        queue_head[w] = node;
    queue_tail[w] = node;

    if (round_ready())
        write_rounds();
}

/*
 * The main thread: start, stop and the removal of old files. And what any
 * thread may ask.
 */

int init_binlog(void)
{
    written_last = binlog_index;
    if (open_file(binlog_index + 1) < 0)
        return -1;
    queue_head = calloc((size_t)writer_count(), sizeof(batch_node *));
    if (queue_head == NULL)
        return -1;
    queue_tail = calloc((size_t)writer_count(), sizeof(batch_node *));
    if (queue_tail == NULL)
        return -1;
    pending = calloc((size_t)writer_count(), sizeof(binlog_buf));
    if (pending == NULL)
        return -1;
    requests = calloc((size_t)writer_count(), sizeof(request_list));
    if (requests == NULL)
        return -1;

    nw_exe_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.queue_size = 1 << 20;
    nw_exe_type type;
    memset(&type, 0, sizeof(type));
    type.on_task = on_task;
    type.on_thread_start = on_thread_start;
    exe = nw_exe_create(&cfg, &type, NULL);
    if (exe == NULL)
        return -1;
    active = true;
    return 0;
}

void fini_binlog(void)
{
    if (exe == NULL)
        return;
    nw_exe_stop(exe);
    for (int i = 0; i < writer_count(); i++) {
        if (pending[i].size)
            log_error("binlog: %zu bytes of writer %d were left unwritten at the stop", pending[i].size, i);
    }
    if (write_fd >= 0) {
        fdatasync(write_fd);
        close(write_fd);
        write_fd = -1;
    }
    log_info("binlog: %"PRIu64" records written, the last is %"PRIu64, written_count, written_last);
}

void binlog_clean(uint64_t index)
{
    size_t count;
    file_info *files;
    if (list_files(&files, &count) < 0)
        return;     /* none removed this time */
    /* file i holds the records from its start to the start of i + 1, minus
     * one; the last one is being written */
    for (size_t i = 0; i + 1 < count; i++) {
        if (files[i + 1].start - 1 <= index) {
            if (unlink(files[i].path) == 0)
                log_info("binlog: %s removed", files[i].path);
        }
    }
    free(files);
}

bool binlog_broken(void)
{
    return __atomic_load_n(&broken, __ATOMIC_SEQ_CST);
}

uint64_t binlog_written(void)
{
    return __atomic_load_n(&written_last, __ATOMIC_ACQUIRE);
}
