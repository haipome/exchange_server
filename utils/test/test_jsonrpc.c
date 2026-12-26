/* the text of replies, and the parameters: ut_jsonrpc.h. The replies over rpc
 * are in the tests of the services */
#include <stdio.h>
#include <string.h>
#include "ut_define.h"
#include "ut_jsonrpc.h"
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void test_replies(void)
{
    json_writer json;
    json_writer_init(&json, 0);
    uint64_t id = UINT64_MAX;
    jsonrpc_put_error(&json, ERR_ORDER_NOT_FOUND, &id);
    CHECK(strcmp(json_writer_data(&json, NULL), "{\"error\":{\"code\":12,\"message\":\"order not found\"},\"result\":null,"
            "\"id\":18446744073709551615}") == 0);
    jsonrpc_put_error(&json, ERR_INVALID_ARGUMENT, NULL);
    CHECK(strcmp(json_writer_data(&json, NULL), "{\"error\":{\"code\":1,\"message\":\"invalid argument\"},\"result\":null,"
            "\"id\":null}") == 0);
    /* a result that was given up half way leaves nothing behind */
    jsonrpc_begin_result(&json);
    json_begin_arr(&json);
    jsonrpc_begin_result(&json);
    json_put_str(&json, "success");
    jsonrpc_end_result(&json, 7);
    CHECK(strcmp(json_writer_data(&json, NULL), "{\"error\":null,\"result\":\"success\",\"id\":7}") == 0);
    json_writer_clear(&json);

    /* every code but "internal error" has a message of its own */
    for (int i = ERR_INVALID_ARGUMENT; i <= ERR_NO_LIQUIDITY; i++) {
        for (int j = ERR_INVALID_ARGUMENT; j < i; j++)
            CHECK(strcmp(jsonrpc_error_text(i), jsonrpc_error_text(j)) != 0);
    }
    CHECK(strcmp(jsonrpc_error_text(12345), "internal error") == 0);
}

static void test_params(void)
{
    const char *text = "[0, 4294967295, 4294967296, -1, 1.5, \"7\", null, \"\", \"abc\", \"abcd\", \"a\\u0000b\"]";
    json_val *params = json_parse(text, strlen(text), 0, NULL);
    CHECK(params != NULL);
    uint32_t v = 9;
    CHECK(jsonrpc_get_uint32(params, 0, &v) == 0 && v == 0);
    CHECK(jsonrpc_get_uint32(params, 1, &v) == 0 && v == UINT32_MAX);
    for (size_t i = 2; i <= 6; i++)
        CHECK(jsonrpc_get_uint32(params, i, &v) < 0);
    CHECK(jsonrpc_get_uint32(params, 11, &v) < 0 && v == UINT32_MAX);

    char name[4] = "xyz";
    CHECK(jsonrpc_get_name(params, 9, name, sizeof(name)) < 0);        /* too long */
    CHECK(jsonrpc_get_name(params, 10, name, sizeof(name)) < 0);       /* a \0 in it */
    CHECK(jsonrpc_get_name(params, 0, name, sizeof(name)) < 0);
    CHECK(jsonrpc_get_name(params, 11, name, sizeof(name)) < 0);
    CHECK(strcmp(name, "xyz") == 0);
    CHECK(jsonrpc_get_name(params, 8, name, sizeof(name)) == 0 && strcmp(name, "abc") == 0);
    CHECK(jsonrpc_get_name(params, 7, name, sizeof(name)) == 0 && strcmp(name, "") == 0);
    json_free(params);
}

int main(void)
{
    test_replies();
    test_params();
    printf(fails ? "%d failures\n" : "jsonrpc tests ok\n", fails);
    return fails != 0;
}
