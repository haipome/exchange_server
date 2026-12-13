/*
 * The binlog, see me_binlog.h and doc/matchengine_design.md, 9.
 *
 * A record on disk:
 *
 *   | size u32 | crc32 u32 | index u64 | type u8 | payload |
 *
 * size counts what follows the crc32 (index, type, payload), and crc32 is
 * the one of those bytes. The records of the files are the sequence
 * numbers 1, 2, 3 ... without a gap; a file is named by the number of its
 * first record, binlog/<20 digits>.bin.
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
# include <sys/stat.h>

# include "me_binlog.h"
# include "me_config.h"
# include "me_balance.h"
# include "me_order.h"
# include "me_market.h"
# include "me_funds.h"
# include "nw_exe.h"
# include "ut_pack.h"
# include "ut_crc32.h"
# include "ut_log.h"
# include "ut_misc.h"

# define RECORD_HEAD    8           /* size and crc32 */
# define RECORD_MAX     1024        /* the biggest record, with room */
# define BUF_INIT       (64 << 10)
# define MAX_WRITERS    256         /* writer_num is 1 to 256, see me_config.c */

typedef struct binlog_buf {
    char  *data;
    size_t size;
    size_t cap;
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
    uint64_t round;
    uint64_t watermark;
    binlog_buf *buf;
} batch_task;

typedef struct batch_node {
    batch_task task;
    struct batch_node *next;
} batch_node;

/* a record read from a file */
typedef struct record_view {
    uint64_t index;
    uint8_t  type;
    void    *payload;
    size_t   payload_size;
    size_t   size;          /* of the record, head included */
} record_view;

/* a buffer of records in order, read from the front */
typedef struct rec_reader {
    const char *data;
    size_t      size;
    size_t      pos;
    uint64_t    index;      /* of the record at pos, UINT64_MAX at the end */
    size_t      len;        /* of the record at pos, head included */
} rec_reader;

/* what the merge of a round gives */
typedef struct round_result {
    uint64_t   last;        /* the last record in out */
    uint64_t   count;       /* the records in out */
    binlog_buf rest;        /* the records above the watermark */
} round_result;

/* the last sequence number given, see me_binlog.h */
uint64_t binlog_index;

/* the writers: the buffer of each, and its number */
static __thread binlog_buf *tl_buf;
static __thread int tl_writer = -1;

/* records are kept from init_binlog on */
static bool active;

/* the directory of the files */
static char binlog_dir[1100];

/* the thread of the binlog */
static nw_exe      *exe;
static batch_node **queue_head;     /* a queue of batches for every writer */
static batch_node **queue_tail;
static binlog_buf   carry;          /* records above the last watermark */
static binlog_buf   out;            /* the records of a round, to the file */
static uint64_t     written_last;   /* the last sequence number in a file */
static uint64_t     written_count;
static int          fd = -1;        /* the file being written */
static uint64_t     file_size;

/*
 * A record that can't be written (the disk, memory) leaves the binlog
 * broken: nothing more is written, so that the files stay a whole run of
 * records, from which a restart gets the state as it was then; and the
 * requests that change the state are refused (binlog_broken), as they
 * would be lost. The process is to be restarted.
 */
static int broken;

/*
 * Records.
 */

static int buf_reserve(binlog_buf *b, size_t need)
{
    if (b->cap - b->size >= need)
        return 0;
    size_t cap = b->cap ? b->cap : BUF_INIT;
    while (cap - b->size < need)
        cap *= 2;
    char *data = realloc(b->data, cap);
    if (data == NULL)
        return -1;
    b->data = data;
    b->cap = cap;
    return 0;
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
        log_fatal("out of memory: a binlog record is lost");
        return NULL;
    }
    *left = RECORD_MAX - RECORD_HEAD - 9;
    return tl_buf->data + tl_buf->size + RECORD_HEAD + 9;
}

static void record_end(uint8_t type, void *end)
{
    char *start = tl_buf->data + tl_buf->size;
    size_t body = (size_t)((char *)end - (start + RECORD_HEAD));
    uint64_t index = __atomic_add_fetch(&binlog_index, 1, __ATOMIC_SEQ_CST);
    void *p = start + RECORD_HEAD;
    size_t left = 9;
    pack_uint64_le(&p, &left, index);
    pack_char(&p, &left, type);
    /* the crc32 is computed by the binlog thread, not under the lock of
     * what changed */
    p = start;
    left = RECORD_HEAD;
    pack_uint32_le(&p, &left, (uint32_t)body);
    pack_uint32_le(&p, &left, 0);
    tl_buf->size += RECORD_HEAD + body;
}

void binlog_pack_balance(void **p, size_t *left, uint32_t user_id, uint32_t asset_id, const balance_t *b)
{
    pack_uint32_le(p, left, user_id);
    pack_uint32_le(p, left, asset_id);
    pack_dec(p, left, b->available);
    pack_dec(p, left, b->frozen);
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

void binlog_pack_order(void **p, size_t *left, const order_t *o)
{
    pack_uint64_le(p, left, o->id);
    pack_uint32_le(p, left, o->market->id);
    pack_uint32_le(p, left, o->user_id);
    pack_uint32_le(p, left, o->side);
    pack_uint32_le(p, left, o->option);
    pack_double_le(p, left, o->create_time);
    pack_double_le(p, left, o->update_time);
    pack_dec(p, left, o->price);
    pack_dec(p, left, o->amount);
    pack_dec(p, left, o->left);
    pack_dec(p, left, o->frozen);
    pack_dec(p, left, o->filled_stock);
    pack_dec(p, left, o->filled_money);
    pack_dec(p, left, o->money_fee);
    pack_dec(p, left, o->stock_fee);
    pack_varstr(p, left, o->source, strlen(o->source));
}

/* an order as pack_order wrote it; market NULL if it is not configured */
static int unpack_order(void **p, size_t *left, order_t *o)
{
    const char *source;
    size_t source_len;
    uint32_t market_id;
    memset(o, 0, sizeof(*o));
    ERR_RET_LN(unpack_uint64_le(p, left, &o->id));
    ERR_RET_LN(unpack_uint32_le(p, left, &market_id));
    ERR_RET_LN(unpack_uint32_le(p, left, &o->user_id));
    ERR_RET_LN(unpack_uint32_le(p, left, &o->side));
    ERR_RET_LN(unpack_uint32_le(p, left, &o->option));
    ERR_RET_LN(unpack_double_le(p, left, &o->create_time));
    ERR_RET_LN(unpack_double_le(p, left, &o->update_time));
    ERR_RET_LN(unpack_dec(p, left, &o->price));
    ERR_RET_LN(unpack_dec(p, left, &o->amount));
    ERR_RET_LN(unpack_dec(p, left, &o->left));
    ERR_RET_LN(unpack_dec(p, left, &o->frozen));
    ERR_RET_LN(unpack_dec(p, left, &o->filled_stock));
    ERR_RET_LN(unpack_dec(p, left, &o->filled_money));
    ERR_RET_LN(unpack_dec(p, left, &o->money_fee));
    ERR_RET_LN(unpack_dec(p, left, &o->stock_fee));
    ERR_RET_LN(unpack_varstr(p, left, &source, &source_len));
    o->market = market_get_id(market_id);
    if (o->market == NULL)
        log_error("restore: market id %u is not in markets.json, order %"PRIu64" is dropped", market_id, o->id);
    sstrncpy(o->source, source, sizeof(o->source));
    return 0;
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

void binlog_pack_market(void **p, size_t *left, const market_t *m)
{
    pack_uint32_le(p, left, m->id);
    pack_uint32_le(p, left, m->status);
    pack_dec(p, left, m->last);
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

void binlog_pack_funds(void **p, size_t *left, const funds_key *key, double time)
{
    pack_uint32_le(p, left, key->user_id);
    pack_uint32_le(p, left, key->asset_id);
    pack_varstr(p, left, key->business, strlen(key->business));
    pack_uint64_le(p, left, key->business_id);
    pack_double_le(p, left, time);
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

void binlog_pack_global(void **p, size_t *left)
{
    pack_uint64_le(p, left, __atomic_load_n(&order_id_last, __ATOMIC_RELAXED));
    pack_uint64_le(p, left, __atomic_load_n(&trade_id_last, __ATOMIC_RELAXED));
}

void binlog_global(void)
{
    size_t left;
    void *p = record_begin(&left);
    if (p == NULL)
        return;
    binlog_pack_global(&p, &left);
    record_end(BINLOG_GLOBAL, p);
}

int binlog_thread_init(int index)
{
    tl_buf = calloc(1, sizeof(binlog_buf));
    if (tl_buf == NULL)
        return -1;
    if (buf_reserve(tl_buf, BUF_INIT) < 0) {
        free(tl_buf);
        tl_buf = NULL;
        return -1;
    }
    tl_writer = index;
    return 0;
}

void binlog_thread_fini(void)
{
    if (tl_buf) {
        free(tl_buf->data);
        free(tl_buf);
        tl_buf = NULL;
    }
}

/*
 * Applying a record, while the state is restored: a function each kind,
 * which reads its fields one by one. A field that can't be read gives
 * minus the line of it.
 */

static int apply_balance(void *p, size_t left)
{
    uint32_t user_id, asset_id;
    balance_t b;
    ERR_RET_LN(unpack_uint32_le(&p, &left, &user_id));
    ERR_RET_LN(unpack_uint32_le(&p, &left, &asset_id));
    ERR_RET_LN(unpack_dec(&p, &left, &b.available));
    ERR_RET_LN(unpack_dec(&p, &left, &b.frozen));

    const asset_t *asset = asset_get_id(asset_id);
    if (asset == NULL) {
        log_error("restore: asset id %u is not in assets.json, a balance of user %u is dropped", asset_id, user_id);
        return 0;
    }
    balance_user u;
    if (balance_lock_write(&u, user_id) < 0)
        return -1;
    int ret = balance_set(&u, asset, &b);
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

static int apply_global(void *p, size_t left)
{
    uint64_t order_id, trade_id;
    ERR_RET_LN(unpack_uint64_le(&p, &left, &order_id));
    ERR_RET_LN(unpack_uint64_le(&p, &left, &trade_id));

    if (order_id > order_id_last)
        order_id_last = order_id;
    if (trade_id > trade_id_last)
        trade_id_last = trade_id;
    return 0;
}

int binlog_apply(uint8_t type, void *p, size_t left)
{
    switch (type) {
    case BINLOG_BALANCE:
        return apply_balance(p, left);
    case BINLOG_ORDER:
        return apply_order(p, left);
    case BINLOG_ORDER_DEL:
        return apply_order_del(p, left);
    case BINLOG_MARKET:
        return apply_market(p, left);
    case BINLOG_FUNDS:
        return apply_funds(p, left);
    case BINLOG_GLOBAL:
        return apply_global(p, left);
    default:
        return -1;
    }
}

/*
 * The files.
 */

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

/* the whole of a file in memory: 0, or -1 (logged). A read that fails is
 * an error, never a file shorter than it is */
static int read_whole_file(int fd, const char *path, char **data, size_t *size)
{
    struct stat st;
    if (fstat(fd, &st) < 0) {
        log_error("binlog: stat %s: %s", path, strerror(errno));
        return -1;
    }
    size_t want = (size_t)st.st_size;
    char *buf = malloc(want ? want : 1);
    if (buf == NULL) {
        log_error("binlog: out of memory for %s, %zu bytes", path, want);
        return -1;
    }
    size_t got = 0;
    while (got < want) {
        ssize_t n = pread(fd, buf + got, want - got, (off_t)got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            log_error("binlog: read %s: %s", path, strerror(errno));
            free(buf);
            return -1;
        }
        if (n == 0) {
            log_error("binlog: read %s: %zu bytes of %zu, it got shorter", path, got, want);
            free(buf);
            return -1;
        }
        got += (size_t)n;
    }
    *data = buf;
    *size = want;
    return 0;
}

/* the record at pos of a file: NULL, or why it can't be read (it is cut
 * short or damaged) */
static const char *read_record(char *data, size_t size, size_t pos, record_view *r)
{
    void *p = data + pos;
    size_t left = size - pos;
    uint32_t body;
    uint32_t crc;
    if (unpack_uint32_le(&p, &left, &body) < 0)
        return "cut short";
    if (unpack_uint32_le(&p, &left, &crc) < 0)
        return "cut short";
    if (body < 9)
        return "cut short";
    if (body > left)
        return "cut short";
    if (ut_crc32(p, body) != crc)
        return "checksum";

    size_t rest = body;
    unpack_uint64_le(&p, &rest, &r->index);
    unpack_char(&p, &rest, &r->type);
    r->payload = p;
    r->payload_size = rest;
    r->size = RECORD_HEAD + body;
    return NULL;
}

/*
 * Read a file: apply the records above `from`. *last is the last sequence
 * number seen so far (to check there is no gap). Returns the records
 * applied, or -1; a record cut short or damaged at the end of the last
 * file is cut off the file, anywhere else it is an error.
 */
static int64_t replay_file(const file_info *f, bool is_last, uint64_t from, uint64_t *last)
{
    int64_t result = -1;
    char *data = NULL;
    size_t size = 0;
    int64_t applied = 0;
    size_t pos = 0;
    const char *bad = NULL;     /* why the record at pos can't be read */
    int fd = open(f->path, O_RDWR);
    if (fd < 0) {
        log_error("binlog: open %s: %s", f->path, strerror(errno));
        return -1;
    }
    ERR_GOTO(read_whole_file(fd, f->path, &data, &size), done);

    while (pos < size) {
        record_view r;
        bad = read_record(data, size, pos, &r);
        if (bad != NULL)
            break;
        if (r.index != *last + 1) {
            log_error("binlog: %s: record %"PRIu64" after %"PRIu64": a gap", f->path, r.index, *last);
            goto done;
        }
        *last = r.index;
        if (r.index > from) {
            if (binlog_apply(r.type, r.payload, r.payload_size) < 0) {
                log_error("binlog: %s: record %"PRIu64" of type %u can't be applied", f->path, r.index, r.type);
                goto done;
            }
            applied++;
        }
        pos += r.size;
    }

    if (bad != NULL) {
        if (!is_last) {
            log_error("binlog: %s: %s at byte %zu, and files follow it", f->path, bad, pos);
            goto done;
        }
        log_error("binlog: %s: %s at byte %zu, the end of the file is cut off", f->path, bad, pos);
        if (ftruncate(fd, (off_t)pos) < 0) {
            log_error("binlog: ftruncate %s: %s", f->path, strerror(errno));
            goto done;
        }
    }
    result = applied;

done:
    free(data);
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
    size_t first = 0;
    for (size_t i = 0; i < count; i++) {
        if (files[i].start <= from + 1)
            first = i;
    }
    if (count > 0 && files[first].start > from + 1) {
        log_error("binlog: the records after %"PRIu64" (the snapshot) are missing: the first file starts at %"PRIu64,
                from, files[first].start);
        free(files);
        return -1;
    }

    /* every record follows the one before, from the first of the first
     * file on, across the files */
    uint64_t last = files[first].start - 1;
    int64_t applied = 0;
    for (size_t i = first; i < count; i++) {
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
 * The thread of the binlog: batches of the writers, merged and written.
 */

/* a record can't be written: the binlog is broken, see `broken` */
static void break_binlog(const char *why)
{
    if (__atomic_exchange_n(&broken, 1, __ATOMIC_SEQ_CST) == 0)
        log_fatal("binlog: %s: no more is written, requests that change the state are refused, "
                "restart the process", why);
}

bool binlog_broken(void)
{
    return __atomic_load_n(&broken, __ATOMIC_SEQ_CST);
}

static int open_file(uint64_t start)
{
    char path[1400];
    snprintf(path, sizeof(path), "%s/%020"PRIu64".bin", binlog_dir, start);
    int f = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (f < 0) {
        log_fatal("binlog: open %s: %s", path, strerror(errno));
        return -1;
    }
    struct stat st;
    file_size = fstat(f, &st) == 0 ? (uint64_t)st.st_size : 0;
    if (fd >= 0)
        close(fd);
    fd = f;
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
    if (file_size >= settings.binlog_file_size) {
        uint64_t first;
        void *p = out.data + RECORD_HEAD;
        size_t left = 8;
        unpack_uint64_le(&p, &left, &first);
        open_file(first);
    }
    size_t done = 0;
    while (done < out.size) {
        ssize_t n = write(fd, out.data + done, out.size - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            char why[300];
            snprintf(why, sizeof(why), "write: %s", strerror(errno));
            /* what went of this write would be a torn record: cut back */
            if (done > 0 && ftruncate(fd, (off_t)file_size) < 0)
                log_fatal("binlog: ftruncate: %s, the file ends with a torn record", strerror(errno));
            break_binlog(why);
            out.size = 0;
            return -1;
        }
        done += (size_t)n;
    }
    if (settings.binlog_fsync)
        fdatasync(fd);
    file_size += out.size;
    out.size = 0;
    return 0;
}

static void reader_peek(rec_reader *r)
{
    if (r->pos + RECORD_HEAD + 9 > r->size) {
        r->index = UINT64_MAX;
        return;
    }
    void *p = (char *)r->data + r->pos;
    size_t left = r->size - r->pos;
    uint32_t body;
    uint32_t crc;
    unpack_uint32_le(&p, &left, &body);
    unpack_uint32_le(&p, &left, &crc);
    unpack_uint64_le(&p, &left, &r->index);
    r->len = RECORD_HEAD + body;
}

static void reader_init(rec_reader *r, const binlog_buf *b)
{
    r->data = b->data;
    r->size = b->size;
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

/* 0, or -1 if memory ran out */
static int buf_append(binlog_buf *b, const char *data, size_t len)
{
    if (buf_reserve(b, len) < 0)
        return -1;
    memcpy(b->data + b->size, data, len);
    b->size += len;
    return 0;
}

/* a record to out, with its crc32: 0, or -1 if memory ran out */
static int out_append(const char *record, size_t len)
{
    size_t at = out.size;
    if (buf_append(&out, record, len) < 0)
        return -1;
    uint32_t crc = ut_crc32(out.data + at + RECORD_HEAD, len - RECORD_HEAD);
    void *p = out.data + at + 4;
    size_t left = 4;
    pack_uint32_le(&p, &left, crc);
    return 0;
}

/*
 * The first batch of every writer, off its queue. *watermark is the lowest
 * of theirs: every record up to it is there, in the batches or the carry.
 * If one batch is the final (every writer has stopped), it is UINT64_MAX:
 * all of it.
 */
static void take_batches(batch_node **nodes, uint64_t *watermark)
{
    uint64_t lowest = UINT64_MAX;
    bool final = false;
    for (int i = 0; i < settings.writer_num; i++) {
        batch_node *node = queue_head[i];
        queue_head[i] = node->next;
        if (queue_head[i] == NULL)
            queue_tail[i] = NULL;
        if (node->task.watermark < lowest)
            lowest = node->task.watermark;
        if (node->task.final)
            final = true;
        nodes[i] = node;
    }
    if (final)
        lowest = UINT64_MAX;
    *watermark = lowest;
}

static void free_batches(batch_node **nodes)
{
    for (int i = 0; i < settings.writer_num; i++) {
        free(nodes[i]->task.buf->data);
        free(nodes[i]->task.buf);
        free(nodes[i]);
    }
}

/*
 * Merge the readers, each in order, into one order: a record up to the
 * watermark goes to out, one above it to rest (the carry of the next
 * round). result->last is the last record in out, result->count how
 * many went.
 */
static void merge_readers(rec_reader *readers, int count, uint64_t watermark, round_result *result)
{
    for (;;) {
        rec_reader *r = lowest_reader(readers, count);
        if (r == NULL)
            break;
        const char *record = r->data + r->pos;
        if (binlog_broken()) {
            /* nothing more goes to the files */
        } else if (r->index <= watermark) {
            if (r->index != result->last + 1)
                log_fatal("bug: binlog record %"PRIu64" after %"PRIu64, r->index, result->last);
            if (out_append(record, r->len) < 0) {
                break_binlog("out of memory for the records of a round");
            } else {
                result->last = r->index;
                result->count++;
            }
        } else {
            if (buf_append(&result->rest, record, r->len) < 0)
                break_binlog("out of memory for the records carried to the next round");
        }
        r->pos += r->len;
        reader_peek(r);
    }
}

/*
 * A round: the first batch of every writer is there. The batches and the
 * carry are each in order: merged, what is <= the lowest watermark is
 * written (with its crc32), the rest carried to the next round.
 */
static void write_round(void)
{
    batch_node *nodes[MAX_WRITERS];
    uint64_t watermark;
    take_batches(nodes, &watermark);

    /* the carry of the last round, and the batch of every writer */
    rec_reader readers[MAX_WRITERS + 1];
    int count = settings.writer_num + 1;
    reader_init(&readers[0], &carry);
    for (int i = 0; i < settings.writer_num; i++)
        reader_init(&readers[i + 1], nodes[i]->task.buf);

    /* the last record in out is counted written once it is in the file */
    round_result result;
    result.last = written_last;
    result.count = 0;
    result.rest = (binlog_buf){ NULL, 0, 0 };
    merge_readers(readers, count, watermark, &result);

    if (write_out() == 0) {
        __atomic_store_n(&written_last, result.last, __ATOMIC_RELAXED);
        written_count += result.count;
    }

    free(carry.data);
    carry = result.rest;
    free_batches(nodes);
}

static int on_thread_start(nw_exe *e)
{
    pthread_setname_np(pthread_self(), "me_binlog");
    return 0;
}

static void on_task(nw_exe *e, void *data, size_t size)
{
    batch_node *node = malloc(sizeof(batch_node));
    if (node == NULL) {
        batch_task *task = data;
        break_binlog("out of memory for a batch");
        free(task->buf->data);
        free(task->buf);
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

    for (;;) {
        for (int i = 0; i < settings.writer_num; i++) {
            if (queue_head[i] == NULL)
                return;
        }
        write_round();
    }
}

void binlog_flush_thread(uint64_t round, bool final)
{
    if (tl_buf == NULL)
        return;
    /* the counters, if they moved since this thread wrote them last (an
     * idle engine writes nothing); then the watermark: every number this
     * thread gives from now on is above it */
    static __thread uint64_t last_order, last_trade;
    uint64_t order = __atomic_load_n(&order_id_last, __ATOMIC_RELAXED);
    uint64_t trade = __atomic_load_n(&trade_id_last, __ATOMIC_RELAXED);
    if (order != last_order || trade != last_trade) {
        binlog_global();
        last_order = order;
        last_trade = trade;
    }
    batch_task task;
    task.writer = tl_writer;
    task.final = final;
    task.round = round;
    task.watermark = __atomic_load_n(&binlog_index, __ATOMIC_SEQ_CST);
    task.buf = tl_buf;

    /* a new buffer for what comes next; with none, the records wait for the
     * next round, but the final round has no next: it goes without one */
    binlog_buf *fresh = calloc(1, sizeof(binlog_buf));
    if (fresh != NULL && buf_reserve(fresh, BUF_INIT) < 0) {
        free(fresh);
        fresh = NULL;
    }
    if (fresh == NULL && !final) {
        log_fatal("out of memory: the binlog of this round waits for the next");
        return;
    }
    while (nw_exe_add(exe, &task, sizeof(task)) < 0)
        usleep(100);
    tl_buf = fresh;
}

int init_binlog(void)
{
    written_last = binlog_index;
    if (open_file(binlog_index + 1) < 0)
        return -1;
    queue_head = calloc((size_t)settings.writer_num, sizeof(batch_node *));
    queue_tail = calloc((size_t)settings.writer_num, sizeof(batch_node *));
    if (queue_head == NULL || queue_tail == NULL)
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
    if (carry.size)
        log_error("binlog: %zu bytes were left unwritten at the stop", carry.size);
    if (fd >= 0) {
        fdatasync(fd);
        close(fd);
        fd = -1;
    }
    log_info("binlog: %"PRIu64" records written, the last is %"PRIu64, written_count, written_last);
}

uint64_t binlog_written(void)
{
    return __atomic_load_n(&written_last, __ATOMIC_RELAXED);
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
