/*
 * The assets, see me_asset.h.
 */

# include <stdio.h>
# include <stdlib.h>
# include <string.h>

# include "me_asset.h"
# include "ut_misc.h"
# include "ut_config.h"
# include "ut_dict.h"

static asset_t *assets;
static size_t   count;
static dict_t  *by_name;
static dict_t  *by_id;

static uint32_t str_hash(const void *key)
{
    return dict_hash_str(key);
}

static int str_compare(const void *a, const void *b)
{
    return strcmp(a, b);
}

static uint32_t id_hash(const void *key)
{
    return dict_hash_u32((uint32_t)(uintptr_t)key);
}

static int id_compare(const void *a, const void *b)
{
    return a != b;
}

/* the fields of an asset; < 0 at the first that is wrong (minus its line), said on stderr */
static int read_asset(const json_val *node, asset_t *a, char **name)
{
    ERR_RET_LN(read_cfg_uint32(node, "id", &a->id, true, 0));
    ERR_RET_LN(read_cfg_str(node, "name", name, true, NULL));
    ERR_RET_LN(read_cfg_int(node, "prec", &a->prec, true, 0));
    return 0;
}

int init_asset(const char *path)
{
    json_val *root = cfg_load_file(path);
    if (root == NULL)
        return -1;      /* said on stderr */
    int ret = -1;
    if (!json_is_arr(root) || json_arr_size(root) == 0) {
        fprintf(stderr, "assets: %s: an array of assets is expected\n", path);
        goto out;
    }

    count = json_arr_size(root);
    assets = calloc(count, sizeof(asset_t));
    if (assets == NULL) {
        fprintf(stderr, "assets: out of memory\n");
        goto out;
    }
    dict_types tn = { str_hash, str_compare, NULL, NULL, NULL, NULL };
    by_name = dict_create(&tn, (uint32_t)count);
    if (by_name == NULL) {
        fprintf(stderr, "assets: out of memory\n");
        goto out;
    }
    dict_types ti = { id_hash, id_compare, NULL, NULL, NULL, NULL };
    by_id = dict_create(&ti, (uint32_t)count);
    if (by_id == NULL) {
        fprintf(stderr, "assets: out of memory\n");
        goto out;
    }

    for (size_t i = 0; i < count; i++) {
        const json_val *node = json_arr_get(root, i);
        asset_t *asset = &assets[i];
        char *name = NULL;
        if (!json_is_obj(node)) {
            fprintf(stderr, "assets: item %zu: not an object\n", i);
            goto out;
        }
        if (read_asset(node, asset, &name) < 0) {
            fprintf(stderr, "assets: item %zu is wrong\n", i);
            free(name);
            goto out;
        }
        size_t len = strlen(name);
        if (len == 0 || len > ASSET_NAME_MAX_LEN) {
            fprintf(stderr, "assets: item %zu: name \"%s\" is empty or longer than %d\n", i, name, ASSET_NAME_MAX_LEN);
            free(name);
            goto out;
        }
        memcpy(asset->name, name, len + 1);
        free(name);
        if (asset->id == 0) {
            fprintf(stderr, "assets: %s: id must be > 0\n", asset->name);
            goto out;
        }
        if (asset->prec < 0 || asset->prec > DEC_MAX_SCALE) {
            fprintf(stderr, "assets: %s: prec %d is not in [0, %d]\n", asset->name, asset->prec, DEC_MAX_SCALE);
            goto out;
        }
        if (dict_find(by_name, asset->name) || dict_find(by_id, (void *)(uintptr_t)asset->id)) {
            fprintf(stderr, "assets: %s: the name or the id %u is there twice\n", asset->name, asset->id);
            goto out;
        }
        if (dict_add(by_name, asset->name, asset) == NULL) {
            fprintf(stderr, "assets: out of memory\n");
            goto out;
        }
        if (dict_add(by_id, (void *)(uintptr_t)asset->id, asset) == NULL) {
            fprintf(stderr, "assets: out of memory\n");
            goto out;
        }
    }
    ret = 0;

out:
    json_free(root);
    return ret;
}

const asset_t *asset_get(const char *name)
{
    dict_entry *e = dict_find(by_name, name);
    return e ? e->val : NULL;
}

const asset_t *asset_get_id(uint32_t id)
{
    dict_entry *e = dict_find(by_id, (void *)(uintptr_t)id);
    return e ? e->val : NULL;
}

size_t asset_count(void)
{
    return count;
}

const asset_t *asset_at(size_t index)
{
    return index < count ? &assets[index] : NULL;
}

size_t asset_index(const asset_t *asset)
{
    return (size_t)(asset - assets);
}

const char *asset_str(const asset_t *asset, dec_t val)
{
    dec_t r;
    if (dec_rescale(&r, val, asset->prec, DEC_ROUND_DOWN) < 0)
        return dec_str(val, false);
    return dec_str(r, false);
}
