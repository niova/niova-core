/* Copyright (C) NIOVA Systems, Inc - All Rights Reserved
 * Unauthorized copying of this file, via any medium is strictly prohibited
 * Proprietary and confidential
 */
#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <isa-l.h>

#include "alloc.h"
#include "ctor.h"
#include "ec.h"
#include "log.h"

REGISTRY_ENTRY_FILE_GENERATE;

static int
niova_ec_build_slot(struct niova_ec_encode_cache *cache, unsigned int k,
                    unsigned int p)
{
    const unsigned int m = k + p;

    uint8_t *encode_matrix = niova_calloc_can_fail(1UL, (size_t)m * k);
    uint8_t *g_tbls        =
        niova_posix_memalign(32UL * k * p, L2_CACHELINE_SIZE_BYTES);

    if (!encode_matrix || !g_tbls)
    {
        niova_free(encode_matrix);
        niova_free(g_tbls);
        return -ENOMEM;
    }

    gf_gen_cauchy1_matrix(encode_matrix, m, k);

    ec_init_tables(k, p, &encode_matrix[k * k], g_tbls);
    niova_free(encode_matrix);

    cache->neec_gtbls[k] = g_tbls;
    return 0;
}

int
niova_ec_init_encode_cache(struct niova_ec_encode_cache *cache,
                           unsigned int k_min, unsigned int k_max,
                           unsigned int p)
{
    if (!cache)
        return -EINVAL;

    if (cache->neec_initialized)
        return (k_min == cache->neec_k_min && k_max == cache->neec_k_max &&
                p == cache->neec_p) ? -EALREADY : -EINVAL;

    if (p == 0 || k_min == 0 || k_min > k_max ||
        (k_max + p) > NIOVA_EC_M_MAX)
        return -EINVAL;

    for (unsigned int k = k_min; k <= k_max; k++)
    {
        int rc = niova_ec_build_slot(cache, k, p);
        if (rc)
        {
            for (unsigned int j = k_min; j < k; j++)
            {
                niova_free(cache->neec_gtbls[j]);
                cache->neec_gtbls[j] = NULL;
            }
            return rc;
        }
    }

    cache->neec_p           = p;
    cache->neec_k_min       = k_min;
    cache->neec_k_max       = k_max;
    cache->neec_initialized = true;

    SIMPLE_LOG_MSG(LL_DEBUG,
                   "niova ec: cached encode tables for k=[%u..%u], p=%u",
                   k_min, k_max, p);
    return 0;
}

void
niova_ec_destroy_encode_cache(struct niova_ec_encode_cache *cache)
{
    if (!cache || !cache->neec_initialized)
        return;

    for (unsigned int k = cache->neec_k_min; k <= cache->neec_k_max; k++)
    {
        niova_free(cache->neec_gtbls[k]);
        cache->neec_gtbls[k] = NULL;
    }
    cache->neec_p           = 0;
    cache->neec_k_min       = 0;
    cache->neec_k_max       = 0;
    cache->neec_initialized = false;
}

/* Pool entries are indexed [k_max][p]. k_min isn't part of the index since,
 * for every current caller, it's a pure function of (k_max, p).
 */
static struct niova_ec_encode_cache *
niovaEcEncodeCachePool[NIOVA_EC_M_MAX + 1][NIOVA_EC_M_MAX + 1];

const struct niova_ec_encode_cache *
niova_ec_encode_cache_pool_get(unsigned int k_min, unsigned int k_max,
                               unsigned int p)
{
    if (p == 0 || k_min == 0 || k_min > k_max || (k_max + p) > NIOVA_EC_M_MAX)
        return NULL;

    struct niova_ec_encode_cache *cache = niovaEcEncodeCachePool[k_max][p];

    if (cache)
    {
        NIOVA_ASSERT(cache->neec_k_min == k_min);
    }
    else
    {
        cache =
            niova_calloc_can_fail(1UL, sizeof(struct niova_ec_encode_cache));

        if (cache && niova_ec_init_encode_cache(cache, k_min, k_max, p))
        {
            niova_free(cache);
            cache = NULL;
        }

        niovaEcEncodeCachePool[k_max][p] = cache;
    }

    return cache;
}

static destroy_ctx_t NIOVA_DESTRUCTOR(EC_ENCODE_CACHE_POOL_CTOR_PRIORITY)
niova_ec_encode_cache_pool_destroy(void)
{
    for (unsigned int k = 0; k <= NIOVA_EC_M_MAX; k++)
    {
        for (unsigned int p = 0; p <= NIOVA_EC_M_MAX; p++)
        {
            struct niova_ec_encode_cache *cache = niovaEcEncodeCachePool[k][p];
            if (cache)
            {
                niova_ec_destroy_encode_cache(cache);
                niova_free(cache);
                niovaEcEncodeCachePool[k][p] = NULL;
            }
        }
    }
}

int
niova_ec_encode(const struct niova_ec_encode_cache *cache, unsigned int k,
                size_t len, uint8_t *const *data, uint8_t **parity)
{
    if (!cache || !cache->neec_initialized ||
        k < cache->neec_k_min || k > cache->neec_k_max ||
        !data || !parity || !len)
        return -EINVAL;

    /* ec_encode_data takes non-const data pointers but does not modify the
     * source buffers
     */
    ec_encode_data((int)len, (int)k, (int)cache->neec_p, cache->neec_gtbls[k],
                   (unsigned char **)(uintptr_t)data,
                   (unsigned char **)parity);

    return 0;
}

int
niova_ec_encode_update(const struct niova_ec_encode_cache *cache,
                       unsigned int k, unsigned int src_idx, size_t len,
                       const uint8_t *src, uint8_t **parity)
{
    if (!cache || !cache->neec_initialized ||
        k < cache->neec_k_min || k > cache->neec_k_max ||
        src_idx >= k || !src || !parity || !len)
        return -EINVAL;

    /* ec_encode_data_update takes non-const data pointers but does not modify
     * the source buffers
     */
    ec_encode_data_update((int)len, (int)k, (int)cache->neec_p, (int)src_idx,
                          cache->neec_gtbls[k],
                          (unsigned char *)(uintptr_t)src,
                          (unsigned char **)parity);

    return 0;
}

/* "Erased" means missing: the fragment's index is known, but its data is
 * unavailable (failed disk, failed read, unreachable peer).
 *
 * Check erased_idx[] and copy it into frag_err_list[].
 * Sets frag_erased_map[frag] = 1 for each erased fragment; the caller must pass
 * it zeroed. A fragment already marked means a duplicate.
 */
static int
niova_ec_validate_erased(const unsigned int *erased_idx, unsigned int nerrs,
                         unsigned int p, unsigned int m,
                         uint8_t *frag_err_list,
                         uint8_t *frag_erased_map)
{
    if (!erased_idx || nerrs == 0 || nerrs > p)
        return -EINVAL;

    for (unsigned int i = 0; i < nerrs; i++)
    {
        if (erased_idx[i] >= m || frag_erased_map[erased_idx[i]])
            return -EINVAL;
        frag_erased_map[erased_idx[i]] = 1;
        frag_err_list[i] = (uint8_t)erased_idx[i];
    }

    return 0;
}

/* Check survivor_idx[] holds exactly k unique, non-erased indices and copy it
 * into decode_index[]. The order is kept: it sets the decode matrix row order.
 */
static int
niova_ec_validate_survivors(const unsigned int *survivor_idx,
                            unsigned int nsurvivors, unsigned int k,
                            unsigned int m, const uint8_t *frag_erased_map,
                            uint8_t *decode_index)
{
    if (!survivor_idx || nsurvivors != k)
        return -EINVAL;

    uint8_t seen[NIOVA_EC_M_MAX] = {0};
    for (unsigned int i = 0; i < nsurvivors; i++)
    {
        if (survivor_idx[i] >= m || seen[survivor_idx[i]] ||
            frag_erased_map[survivor_idx[i]])
            return -EINVAL;

        seen[survivor_idx[i]] = 1;
        decode_index[i] = (uint8_t)survivor_idx[i];
    }

    return 0;
}

/* Following ISA-L's ec_simple_example.c, invert the selected kxk encode
 * submatrix; Cauchy construction guarantees invertibility.
 * Inverse rows rebuild data fragments. To rebuild parity, multiply its
 * original encode row by the inverse.
 */
static int
niova_ec_gen_decode_matrix(const uint8_t *encode_matrix, uint8_t *decode_matrix,
                           uint8_t *invert_matrix, uint8_t *temp_matrix,
                           uint8_t *decode_index, const uint8_t *frag_err_list,
                           unsigned int nerrs, unsigned int k)
{
    uint8_t *b = temp_matrix;

    // Row i of b is the encode row of survivor decode_index[i].
    for (unsigned int i = 0; i < k; i++)
    {
        for (unsigned int j = 0; j < k; j++)
            b[k * i + j] = encode_matrix[k * decode_index[i] + j];
    }

    if (gf_invert_matrix(b, invert_matrix, (int)k) < 0)
        return -EINVAL;

    for (unsigned int i = 0; i < nerrs; i++)
    {
        if (frag_err_list[i] < k)
        {
            for (unsigned int j = 0; j < k; j++)
                decode_matrix[k * i + j] =
                    invert_matrix[k * frag_err_list[i] + j];
        }
        else
        {
            for (unsigned int j = 0; j < k; j++)
            {
                uint8_t s = 0;
                for (unsigned int n = 0; n < k; n++)
                    s ^= gf_mul(invert_matrix[n * k + j],
                                encode_matrix[k * frag_err_list[i] + n]);
                decode_matrix[k * i + j] = s;
            }
        }
    }
    return 0;
}

int
niova_ec_decode_prepare_selected(struct niova_ec_decode *d, unsigned int k,
                                 unsigned int p,
                                 const unsigned int *erased_idx,
                                 unsigned int nerrs,
                                 const unsigned int *survivor_idx,
                                 unsigned int nsurvivors)
{
    // Same bound as k + p <= NIOVA_EC_M_MAX, written so k + p cannot wrap.
    if (!d || k == 0 || p == 0 || k > NIOVA_EC_M_MAX ||
        p > NIOVA_EC_M_MAX - k)
        return -EINVAL;

    const unsigned int m = k + p;

    uint8_t frag_erased_map[NIOVA_EC_M_MAX] = {0};
    uint8_t frag_err_list[NIOVA_EC_M_MAX];
    uint8_t decode_index[NIOVA_EC_M_MAX];

    int rc = niova_ec_validate_erased(erased_idx, nerrs, p, m,
                                      frag_err_list, frag_erased_map);
    if (rc)
        return rc;

    rc = niova_ec_validate_survivors(survivor_idx, nsurvivors, k, m,
                                     frag_erased_map, decode_index);
    if (rc)
        return rc;

    uint8_t encode_matrix[NIOVA_EC_M_MAX * NIOVA_EC_M_MAX];
    uint8_t decode_matrix[NIOVA_EC_M_MAX * NIOVA_EC_M_MAX];
    uint8_t invert_matrix[NIOVA_EC_M_MAX * NIOVA_EC_M_MAX];
    uint8_t temp_matrix[NIOVA_EC_M_MAX * NIOVA_EC_M_MAX];

    gf_gen_cauchy1_matrix(encode_matrix, (int)m, (int)k);

    uint8_t *g_tbls = niova_posix_memalign(32UL * k * nerrs, L2_CACHELINE_SIZE_BYTES);
    if (!g_tbls)
        return -ENOMEM;

    rc = niova_ec_gen_decode_matrix(encode_matrix, decode_matrix,
                                    invert_matrix, temp_matrix, decode_index,
                                    frag_err_list, nerrs, k);
    if (rc)
    {
        niova_free(g_tbls);
        return rc;
    }

    ec_init_tables((int)k, (int)nerrs, decode_matrix, g_tbls);

    // slot_of_frag[] maps a survivor's frag index to its decode slot.
    // 0xff marks non-survivors, so niova_ec_decode_update() rejects them.
    memcpy(d->decode_index, decode_index, k);
    memset(d->slot_of_frag, 0xff, sizeof(d->slot_of_frag));
    for (unsigned int i = 0; i < k; i++)
        d->slot_of_frag[d->decode_index[i]] = (uint8_t)i;

    for (unsigned int i = 0; i < nerrs; i++)
        d->erased[i] = frag_err_list[i];

    d->k       = k;
    d->nerrs   = nerrs;
    d->g_tbls  = g_tbls;
    return 0;
}

int
niova_ec_decode_prepare(struct niova_ec_decode *d, unsigned int k,
                        unsigned int p, const unsigned int *erased_idx,
                        unsigned int nerrs)
{
    // Same bound as k + p <= NIOVA_EC_M_MAX, written so k + p cannot wrap.
    if (!d || k == 0 || p == 0 || k > NIOVA_EC_M_MAX ||
        p > NIOVA_EC_M_MAX - k)
        return -EINVAL;

    // Validate now because the survivor scan below reads frag_erased_map[].
    // niova_ec_decode_prepare_selected() validates again.
    uint8_t frag_erased_map[NIOVA_EC_M_MAX] = {0};
    uint8_t frag_err_list[NIOVA_EC_M_MAX];
    int rc = niova_ec_validate_erased(erased_idx, nerrs, p, k + p,
                                      frag_err_list, frag_erased_map);
    if (rc)
        return rc;

    // nerrs <= p, so at least k fragments survive and frag stays below m.
    unsigned int survivors[NIOVA_EC_M_MAX];
    for (unsigned int frag = 0, n = 0; n < k; frag++)
    {
        if (!frag_erased_map[frag])
            survivors[n++] = frag;
    }

    return niova_ec_decode_prepare_selected(d, k, p, erased_idx, nerrs,
                                            survivors, k);
}

int
niova_ec_decode_update(const struct niova_ec_decode *d, unsigned int frag_idx,
                       size_t len, const uint8_t *src, uint8_t **rebuilt)
{
    if (!d || !src || !rebuilt || !len || frag_idx >= NIOVA_EC_M_MAX)
        return -EINVAL;

    uint8_t slot = d->slot_of_frag[frag_idx];
    if (slot >= d->k)
        return -ENOENT;

    /* ec_encode_data_update takes non-const data pointers but does not modify
     * the source buffer.
     */
    ec_encode_data_update((int)len, (int)d->k, (int)d->nerrs, (int)slot,
                          d->g_tbls,
                          (unsigned char *)(uintptr_t)src,
                          (unsigned char **)rebuilt);
    return 0;
}

void
niova_ec_decode_release(struct niova_ec_decode *d)
{
    if (!d)
        return;
    niova_free(d->g_tbls);
    d->g_tbls = NULL;
    d->k      = 0;
    d->nerrs  = 0;
}
