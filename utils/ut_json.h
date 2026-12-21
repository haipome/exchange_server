/*
 * hijson - a small, clean JSON library for C.
 *
 * Reading: json_parse() returns the root of an immutable tree of values.
 *          Query it with json_get_xxx / json_arr_xxx / json_obj_xxx and
 *          release everything with a single json_free().
 * Writing: json_writer emits JSON text directly. No tree is built.
 *
 * Usage:   copy hijson.h and hijson.c into your project. Requires C99.
 *
 * Build-time options:
 *   JSON_MAX_DEPTH                          max nesting depth, default 64.
 *                                           It sizes json_writer, so define
 *                                           it for the whole project.
 *   JSON_MALLOC / JSON_REALLOC / JSON_FREE  custom allocator, define all
 *                                           three when compiling hijson.c.
 *   JSON_INDEX_MIN                          objects with more keys than this
 *                                           get an index, default 64. Also
 *                                           for hijson.c only.
 *   JSON_PLAIN_C                            nothing but C99: without it the
 *                                           library uses builtins of gcc and
 *                                           clang, SSE2 and SSSE3 on x86 and
 *                                           NEON on 64-bit ARM, where it
 *                                           finds them. The results are the
 *                                           same. Also for hijson.c only.
 */

#ifndef HIJSON_H
#define HIJSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HIJSON_VERSION "0.1.0"

#ifndef JSON_MAX_DEPTH
#define JSON_MAX_DEPTH 64
#endif
#if JSON_MAX_DEPTH < 1
#error "JSON_MAX_DEPTH must be at least 1"
#endif

/* ------------------------------------------------------------------------
 * Errors
 * --------------------------------------------------------------------- */

enum {
    JSON_OK = 0,
    JSON_ERR_NOMEM,     /* out of memory */
    JSON_ERR_IO,        /* file read/write failed, see errno */
    JSON_ERR_SYNTAX,    /* invalid JSON text */
    JSON_ERR_UTF8,      /* invalid UTF-8 sequence */
    JSON_ERR_DEPTH,     /* nesting deeper than JSON_MAX_DEPTH */
    JSON_ERR_NUMBER,    /* number too large for a double, or NaN/Infinity
                           given to the writer */
    JSON_ERR_USAGE,     /* writer calls in an invalid order; json_parse()
                           given NULL for a text that has a length, or
                           json_parse_inplace() a buffer without its NUL */
    JSON_ERR_NOSPACE    /* writer: the text does not fit in the buffer given
                           to json_writer_init_buf() */
};

typedef struct json_err {
    int         code;   /* JSON_OK or JSON_ERR_xxx */
    size_t      pos;    /* byte offset of the error */
    size_t      line;   /* 1-based, 0 if not applicable */
    size_t      col;    /* 1-based, counted in bytes */
    const char *msg;    /* static string, never NULL */
} json_err;

/* ------------------------------------------------------------------------
 * Reading
 *
 * json_parse() returns the root value of the parsed text. The root owns
 * all memory: every value and every string reached from it stays valid
 * until json_free(root). Values are immutable.
 *
 * The root is the only pointer that is not const, which is what tells it
 * apart from the values found inside it: keep it as json_parse() returned
 * it and give it back to json_free().
 *
 * All query functions accept NULL and return false / 0 / NULL on NULL or
 * on a type mismatch, so lookups can be chained without checks:
 *
 *     json_get_int(json_obj_get(json_obj_get(root, "a"), "b"))
 *
 * The queries are inline functions, which is why the layout of a value is
 * in this header. Read a value through them, not through its fields.
 * --------------------------------------------------------------------- */

typedef struct json_val json_val;

typedef enum json_type {
    JSON_TYPE_NULL,
    JSON_TYPE_BOOL,
    JSON_TYPE_NUM,
    JSON_TYPE_STR,
    JSON_TYPE_ARR,
    JSON_TYPE_OBJ
} json_type;

/*
 * A value is 16 bytes: a tag and a payload. The tag keeps the json_type in
 * bits 0-2, the kind of number in bits 3-4, three marks in bits 5 to 7,
 * and a length in bits 8-63: string bytes, array items or object pairs.
 *
 * The children of a container are stored contiguously. An array of n items
 * has n children, an object of n pairs has 2n: key, value, key, value ...
 * A large object has an index of its keys behind them.
 */
struct json_val {
    uint64_t tag;
    union {
        int64_t         i;
        uint64_t        u;      /* also holds a bool */
        double          d;
        const char     *str;
        const json_val *kids;
    } u;
};

#define JSON_TAG_TYPE       0x07
#define JSON_TAG_KIND       0x1f    /* the type and the kind of number */
#define JSON_TAG_ROOT       0x20
#define JSON_TAG_PLAIN      0x40    /* a string with nothing to escape */
#define JSON_TAG_INDEX      0x80    /* an object with an index of its keys */
#define JSON_TAG_LEN_SHIFT  8

#define JSON_KIND_SINT      (JSON_TYPE_NUM | 0 << 3)    /* negative integer, in u.i */
#define JSON_KIND_UINT      (JSON_TYPE_NUM | 1 << 3)    /* non-negative integer, in u.u */
#define JSON_KIND_REAL      (JSON_TYPE_NUM | 2 << 3)    /* double, in u.d */
#define JSON_KIND_RAW       (JSON_TYPE_NUM | 3 << 3)    /* unconverted text, in u.str */

/* Parse flags */
#define JSON_PARSE_NUM_RAW  0x01    /* keep numbers as text: json_is_num() is
                                       true, read the text with json_get_str().
                                       No precision is lost. */

/*
 * Parse strict RFC 8259 JSON. The input must be valid UTF-8 and contain
 * exactly one value. `err` may be NULL. Returns the root value, or NULL on
 * error.
 *
 * json_parse()          copies the input, `data` is not needed afterwards.
 * json_parse_inplace()  parses in place without copying: `data` is modified,
 *                       also when parsing fails, and on success it then
 *                       belongs to the values. Until json_free()
 *                       it has to stay where it is and must not be changed:
 *                       what the parser checked is not checked again.
 *                       It has to end with a NUL that is not counted in
 *                       `len`: data[len] == '\0'. The parser stops there
 *                       instead of counting bytes.
 * json_parse_file()     reads and parses a whole file.
 */
json_val *json_parse(const char *data, size_t len, uint32_t flags, json_err *err);
json_val *json_parse_inplace(char *data, size_t len, uint32_t flags, json_err *err);
json_val *json_parse_file(const char *path, uint32_t flags, json_err *err);

/* Free a root and everything under it. NULL is allowed. A value that is
 * not a root is left alone. */
void json_free(json_val *root);

/* Type. json_get_type(NULL) returns JSON_TYPE_NULL, use json_is_null() to
 * tell a real null from a missing value. */
static inline json_type json_get_type(const json_val *v)
{
    return v != NULL ? (json_type)(v->tag & JSON_TAG_TYPE) : JSON_TYPE_NULL;
}

static inline bool json_is_null(const json_val *v)
{
    return v != NULL && (v->tag & JSON_TAG_TYPE) == JSON_TYPE_NULL;
}

static inline bool json_is_bool(const json_val *v)
{
    return v != NULL && (v->tag & JSON_TAG_TYPE) == JSON_TYPE_BOOL;
}

/* Any number. */
static inline bool json_is_num(const json_val *v)
{
    return v != NULL && (v->tag & JSON_TAG_TYPE) == JSON_TYPE_NUM;
}

/* An integer that fits in uint64_t. */
static inline bool json_is_uint(const json_val *v)
{
    return v != NULL && (v->tag & JSON_TAG_KIND) == JSON_KIND_UINT;
}

/* An integer that fits in int64_t. */
static inline bool json_is_int(const json_val *v)
{
    if (v == NULL)
        return false;
    return (v->tag & JSON_TAG_KIND) == JSON_KIND_SINT ||
           (json_is_uint(v) && v->u.u <= (uint64_t)INT64_MAX);
}

/* A number with a fraction or an exponent, or an integer too large for
 * 64 bits. */
static inline bool json_is_real(const json_val *v)
{
    return v != NULL && (v->tag & JSON_TAG_KIND) == JSON_KIND_REAL;
}

static inline bool json_is_str(const json_val *v)
{
    return v != NULL && (v->tag & JSON_TAG_TYPE) == JSON_TYPE_STR;
}

static inline bool json_is_arr(const json_val *v)
{
    return v != NULL && (v->tag & JSON_TAG_TYPE) == JSON_TYPE_ARR;
}

static inline bool json_is_obj(const json_val *v)
{
    return v != NULL && (v->tag & JSON_TAG_TYPE) == JSON_TYPE_OBJ;
}

/* Scalars */
static inline bool json_get_bool(const json_val *v)
{
    return json_is_bool(v) && v->u.u != 0;
}

/* 0 unless json_is_int(). An integer has no negative zero: -0 is 0, and
 * is written back as 0, where -0.0 is a real and keeps its sign. */
static inline int64_t json_get_int(const json_val *v)
{
    if (!json_is_int(v))
        return 0;
    return json_is_uint(v) ? (int64_t)v->u.u : v->u.i;
}

/* 0 unless json_is_uint(). */
static inline uint64_t json_get_uint(const json_val *v)
{
    return json_is_uint(v) ? v->u.u : 0;
}

/* Any number, as a double. A number kept as text by JSON_PARSE_NUM_RAW
 * was not converted and gives 0. */
static inline double json_get_real(const json_val *v)
{
    if (json_is_real(v))
        return v->u.d;
    if (json_is_uint(v))
        return (double)v->u.u;
    return json_is_int(v) ? (double)v->u.i : 0;
}

/* The text of a string, NUL-terminated UTF-8. Also the text of a number
 * parsed with JSON_PARSE_NUM_RAW. */
static inline const char *json_get_str(const json_val *v)
{
    if (json_is_str(v) || (v != NULL && (v->tag & JSON_TAG_KIND) == JSON_KIND_RAW))
        return v->u.str;
    return NULL;
}

/* The length in bytes of what json_get_str() returns. */
static inline size_t json_get_len(const json_val *v)
{
    return json_get_str(v) != NULL ? (size_t)(v->tag >> JSON_TAG_LEN_SHIFT) : 0;
}

/* Arrays. Indexing is O(1). */
static inline size_t json_arr_size(const json_val *arr)
{
    return json_is_arr(arr) ? (size_t)(arr->tag >> JSON_TAG_LEN_SHIFT) : 0;
}

static inline const json_val *json_arr_get(const json_val *arr, size_t idx)
{
    return idx < json_arr_size(arr) ? &arr->u.kids[idx] : NULL;
}

/* Objects. Key order is preserved, and the first match wins when a key is
 * duplicated. A lookup compares the keys one by one, which is the fastest
 * way for the objects of ordinary messages; one with more than 64 keys was
 * given an index by the parser, and a lookup in it takes the same time
 * whatever its size. The parser gives the index up when the keys were made
 * to hash alike, which ordinary keys do not: lookups then compare the keys
 * one by one, as they do in a small object. json_obj_key() returns a C string: a key that contains
 * \u0000 appears cut at that point. */
static inline size_t json_obj_size(const json_val *obj)
{
    return json_is_obj(obj) ? (size_t)(obj->tag >> JSON_TAG_LEN_SHIFT) : 0;
}

/* The search in an object that has an index. Only for the function below. */
const json_val *json_obj_index_get_(const json_val *obj, const char *key, size_t len);

/* Inline, so that for a key written in the program, whose length the
 * compiler knows, the comparison takes a few instructions and no call. */
static inline const json_val *json_obj_getn(const json_val *obj, const char *key, size_t len)
{
    size_t n = json_obj_size(obj);
    const json_val *kv;

    if (n == 0 || key == NULL)
        return NULL;
    if (obj->tag & JSON_TAG_INDEX)
        return json_obj_index_get_(obj, key, len);
    for (kv = obj->u.kids; n > 0; n--, kv += 2) {
        if ((size_t)(kv->tag >> JSON_TAG_LEN_SHIFT) != len)
            continue;
        /* Keys of one length are common, as in "bid_1" to "bid_9". Their two
         * ends tell most of them apart before the whole is compared. */
        if (len == 0 || (kv->u.str[0] == key[0] && kv->u.str[len - 1] == key[len - 1] &&
                         memcmp(kv->u.str, key, len) == 0))
            return kv + 1;
    }
    return NULL;
}

static inline const json_val *json_obj_get(const json_val *obj, const char *key)
{
    return key != NULL ? json_obj_getn(obj, key, strlen(key)) : NULL;
}

static inline const char *json_obj_key(const json_val *obj, size_t idx)
{
    return idx < json_obj_size(obj) ? obj->u.kids[idx * 2].u.str : NULL;
}

static inline const json_val *json_obj_val(const json_val *obj, size_t idx)
{
    return idx < json_obj_size(obj) ? &obj->u.kids[idx * 2 + 1] : NULL;
}

/*
 * A member of an object, or an item of an array, read and checked in one
 * call. Each of these returns 0 and stores the value in `*out` when the
 * member or item is there and has the type asked for, as json_get_xxx()
 * understands it: the _real functions take any number that was converted,
 * the _str functions also the text of one kept by JSON_PARSE_NUM_RAW. Otherwise it returns -1 and leaves `*out`
 * as it was, so that a default can be put there first:
 *
 *     if (json_obj_get_str(params, "market", &market) < 0)    // required
 *         return bad_request();
 *     limit = 100;
 *     json_obj_get_int(params, "limit", &limit);              // optional
 *
 *     if (json_arr_get_str(params, 0, &market) < 0)           // by position
 *         return bad_request();
 *
 * `out` can be NULL to only check.
 */

/* The check and the store, for a value that may be NULL. These five serve
 * the functions after them and are not part of the API. */
static inline int json_store_bool_(const json_val *v, bool *out)
{
    if (!json_is_bool(v))
        return -1;
    if (out != NULL)
        *out = json_get_bool(v);
    return 0;
}

static inline int json_store_int_(const json_val *v, int64_t *out)
{
    if (!json_is_int(v))
        return -1;
    if (out != NULL)
        *out = json_get_int(v);
    return 0;
}

static inline int json_store_uint_(const json_val *v, uint64_t *out)
{
    if (!json_is_uint(v))
        return -1;
    if (out != NULL)
        *out = json_get_uint(v);
    return 0;
}

static inline int json_store_real_(const json_val *v, double *out)
{
    if (!json_is_real(v) && !json_is_int(v) && !json_is_uint(v))
        return -1;
    if (out != NULL)
        *out = json_get_real(v);
    return 0;
}

static inline int json_store_str_(const json_val *v, const char **out)
{
    if (json_get_str(v) == NULL)
        return -1;
    if (out != NULL)
        *out = json_get_str(v);
    return 0;
}

static inline int json_obj_get_bool(const json_val *obj, const char *key, bool *out)
{
    return json_store_bool_(json_obj_get(obj, key), out);
}

static inline int json_obj_get_int(const json_val *obj, const char *key, int64_t *out)
{
    return json_store_int_(json_obj_get(obj, key), out);
}

static inline int json_obj_get_uint(const json_val *obj, const char *key, uint64_t *out)
{
    return json_store_uint_(json_obj_get(obj, key), out);
}

static inline int json_obj_get_real(const json_val *obj, const char *key, double *out)
{
    return json_store_real_(json_obj_get(obj, key), out);
}

static inline int json_obj_get_str(const json_val *obj, const char *key, const char **out)
{
    return json_store_str_(json_obj_get(obj, key), out);
}

static inline int json_arr_get_bool(const json_val *arr, size_t idx, bool *out)
{
    return json_store_bool_(json_arr_get(arr, idx), out);
}

static inline int json_arr_get_int(const json_val *arr, size_t idx, int64_t *out)
{
    return json_store_int_(json_arr_get(arr, idx), out);
}

static inline int json_arr_get_uint(const json_val *arr, size_t idx, uint64_t *out)
{
    return json_store_uint_(json_arr_get(arr, idx), out);
}

static inline int json_arr_get_real(const json_val *arr, size_t idx, double *out)
{
    return json_store_real_(json_arr_get(arr, idx), out);
}

static inline int json_arr_get_str(const json_val *arr, size_t idx, const char **out)
{
    return json_store_str_(json_arr_get(arr, idx), out);
}

/*
 * Iteration:
 *
 *     size_t i; const char *k; const json_val *v;
 *     json_arr_foreach(arr, i, v) { ... }
 *     json_obj_foreach(obj, i, k, v) { ... }
 *
 * The array or object is evaluated once, so it can be an expression such
 * as json_obj_get(root, "items").
 */
#define JSON_CAT_(a, b) a##b
#define JSON_CAT(a, b)  JSON_CAT_(a, b)
#define JSON_ITER       JSON_CAT(json_iter_, __LINE__)  /* one name per loop */

#define json_arr_foreach(arr, i, v)                                         \
    for (const json_val *JSON_ITER = ((i) = 0, (arr));                      \
         (i) < json_arr_size(JSON_ITER) &&                                  \
         ((v) = json_arr_get(JSON_ITER, i), 1);                             \
         (i)++)

#define json_obj_foreach(obj, i, k, v)                                      \
    for (const json_val *JSON_ITER = ((i) = 0, (obj));                      \
         (i) < json_obj_size(JSON_ITER) &&                                  \
         ((k) = json_obj_key(JSON_ITER, i),                                 \
          (v) = json_obj_val(JSON_ITER, i), 1);                             \
         (i)++)

/* ------------------------------------------------------------------------
 * Writing
 *
 * A json_writer appends JSON text to a buffer and takes care of commas,
 * quoting, escaping and indentation. It produces one top-level value; call
 * json_writer_reset() to start another one.
 *
 * Errors are sticky: after the first error every call is a no-op, so only
 * the final result needs to be checked.
 *
 * json_put_xxx() writes one value: an item of an array, or the top-level
 * value. json_add_xxx() writes one member of an object, a key with its
 * value.
 *
 *     json_writer w;
 *     json_writer_init(&w, 0);
 *     json_begin_obj(&w);
 *         json_add_int(&w, "id", 42);
 *         json_add_arr(&w, "tags");
 *             json_put_str(&w, "a");
 *             json_put_str(&w, "b");
 *         json_end_arr(&w);
 *     json_end_obj(&w);
 *
 *     size_t len;
 *     const char *text = json_writer_data(&w, &len);
 *     if (text == NULL) { handle json_writer_error(&w); }
 *     json_writer_clear(&w);
 * --------------------------------------------------------------------- */

/* A writer is a variable of yours: on the stack, or inside another
 * structure. The fields are for the library. Set a writer up with one of
 * the functions below and use it through them. */
typedef struct json_writer {
    char    *buf;
    size_t   len;
    size_t   cap;
    bool     fixed;     /* `buf` belongs to the caller and cannot grow */
    uint32_t flags;
    int      err;       /* the first error, JSON_OK if none */
    int      depth;     /* number of open containers */
    uint8_t  state[JSON_MAX_DEPTH + 1];     /* one byte per open container */
} json_writer;

/* Write flags */
#define JSON_WRITE_PRETTY          0x01     /* 4-space indent, one item per line */
#define JSON_WRITE_ESCAPE_UNICODE  0x02     /* output ASCII only, non-ASCII as \uXXXX */

/*
 * json_writer_init()      the text goes to a buffer that grows as needed.
 *                         Call json_writer_clear() to free it; the writer
 *                         is then empty and can be used again.
 * json_writer_init_buf()  the text goes to `buf`, which holds `size` bytes
 *                         including the terminating NUL. Nothing is ever
 *                         allocated and nothing has to be freed. Text that
 *                         does not fit is an error, JSON_ERR_NOSPACE; `buf`
 *                         is never overrun.
 *
 *     char buf[4096];
 *     json_writer w;
 *     json_writer_init_buf(&w, buf, sizeof(buf), 0);
 *     ...
 *     const char *text = json_writer_data(&w, &len);      text == buf
 */
void json_writer_init(json_writer *w, uint32_t flags);
void json_writer_init_buf(json_writer *w, char *buf, size_t size, uint32_t flags);
void json_writer_clear(json_writer *w);

/* Start again: clear the text and the error, keep the buffer. */
void json_writer_reset(json_writer *w);

void json_begin_obj(json_writer *w);
void json_end_obj(json_writer *w);
void json_begin_arr(json_writer *w);
void json_end_arr(json_writer *w);

/* Values. Use these in an array and at the top level. */
void json_put_null(json_writer *w);
void json_put_bool(json_writer *w, bool b);
void json_put_int(json_writer *w, int64_t n);
void json_put_uint(json_writer *w, uint64_t n);
void json_put_real(json_writer *w, double d);       /* the fewest digits that read back as d */
void json_put_str(json_writer *w, const char *s);   /* valid UTF-8, not NULL */
void json_put_strn(json_writer *w, const char *s, size_t len);

/* Append `len` bytes verbatim as one value, e.g. a decimal amount or an
 * already serialized fragment. The caller guarantees it is valid JSON. */
void json_put_raw(json_writer *w, const char *s, size_t len);

/* Append a parsed value, including its whole subtree. NULL is written as
 * null. */
void json_put_val(json_writer *w, const json_val *v);

/*
 * Members of an object: the key and its value in one call. Keys are not
 * checked for duplicates.
 *
 * json_add_obj() and json_add_arr() write the key and begin the container;
 * end it with json_end_obj() or json_end_arr() as usual.
 */
void json_add_null(json_writer *w, const char *key);
void json_add_bool(json_writer *w, const char *key, bool b);
void json_add_int(json_writer *w, const char *key, int64_t n);
void json_add_uint(json_writer *w, const char *key, uint64_t n);
void json_add_real(json_writer *w, const char *key, double d);
void json_add_str(json_writer *w, const char *key, const char *s);
void json_add_strn(json_writer *w, const char *key, const char *s, size_t len);
void json_add_raw(json_writer *w, const char *key, const char *s, size_t len);
void json_add_val(json_writer *w, const char *key, const json_val *v);
void json_add_obj(json_writer *w, const char *key);
void json_add_arr(json_writer *w, const char *key);

/* The key alone, for a key that is not NUL-terminated or a value written
 * in several steps. The next call must write its value. */
void json_put_key(json_writer *w, const char *key);
void json_put_keyn(json_writer *w, const char *key, size_t len);

/*
 * Result. json_writer_data() returns the NUL-terminated text and stores its
 * length in `len` (may be NULL). The pointer is owned by the writer and is
 * valid until the next call on it. Returns NULL if an error occurred. Asking
 * for the text of an unfinished value is itself an error (JSON_ERR_USAGE).
 *
 * json_writer_to_file() writes the same text to a file, replacing its
 * content. Returns 0 on success and -1 on error: either the writer holds
 * an error, which json_writer_error() tells, or the file could not be
 * written, and errno says why. The writer and its text are as before, so
 * the file can be written again elsewhere.
 */
const char *json_writer_data(json_writer *w, size_t *len);
int         json_writer_error(const json_writer *w);    /* JSON_OK or JSON_ERR_xxx */
int         json_writer_to_file(json_writer *w, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* HIJSON_H */
