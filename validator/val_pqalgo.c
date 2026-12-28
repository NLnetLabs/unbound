/*
 * validator/val_pqalgo.c - validator post-quantum security algorithm functions.
 * 
 *  
 *  Copyright (c) 2024, VeriSign, Inc.
 *  All rights reserved.
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted (subject to the limitations in the disclaimer
 *  below) provided that the following conditions are met:
 *
 *    * Redistributions of source code must retain the above copyright notice,
 *      this list of conditions and the following disclaimer.
 *
 *    * Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer in the
 *      documentation and/or other materials provided with the distribution.
 *
 *    * Neither the name of the copyright holder nor the names of its
 *      contributors may be used to endorse or promote products derived from this
 *      software without specific prior written permission.
 *
 *  NO EXPRESS OR IMPLIED LICENSES TO ANY PARTY'S PATENT RIGHTS ARE GRANTED BY
 *  THIS LICENSE. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
 *  CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 *  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
 *  PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 *  CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 *  EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 *  PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 *  BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER
 *  IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 *  ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 *  POSSIBILITY OF SUCH DAMAGE.
*/

/**
 * \file
 *
 * This file contains helper functions for the validator module.
 * These functions take raw data buffers, formatted for crypto verification,
 * and do the library calls (for post-quantum signature algorithms).
 */
#include "config.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* packed_rrset on top to define enum types (forced by c99 standard) */
#include "util/data/packed_rrset.h"
#include "validator/val_pqalgo.h"
#include "validator/val_secalgo.h"
#include "validator/val_nsec3.h"
#include "validator/val_pqc_algo.h"
#include "util/log.h"
#include "util/module.h"
#include "sldns/rrdef.h"
#include "sldns/keyraw.h"
#include "sldns/sbuffer.h"
#include "services/cache/ladder.h"

#ifdef PQC_ALGO_MTL_ENABLED
#include <mtllib/mtllib.h>
#endif
#include <ctype.h>
#include "util/data/msgreply.h"
#include "util/data/dname.h"
#include "util/regional.h"
#include "services/mesh.h"
#include "validator/val_kentry.h"
#include "validator/validator.h"

/**
 * Check if the algorithm is a post-quantum algorithm
 * @param algo: DNSKEY algorithm.
 * @return 1 if it is and 0 if it is not
 */
uint8_t
pqalgo_is_post_quantum_algorithm(int algo)
{
    if(val_algo_id_props(algo) != NULL) {
        return 1;
    }
    return 0;
}

/**
 * Check if the algorithm uses OpenSSL to verify a
 * standalone (non-MTL) algorithm.
 * @param algo: DNSKEY algorithm.
 * @return 1 if it is and 0 if it is not
 */
uint8_t
pqalgo_is_openssl_algorithm(int algo)
{
    PQC_DNSSEC_ALGOS* alg = val_algo_id_props(algo);
    if ((alg != NULL) && (alg->library == ALGO_OPENSSL)) {
        return 1;
    }
    return 0;
}

/**
 * Get the OpenSSL algorithm name for a standalone PQC algorithm.
 * @param algo: DNSKEY algorithm.
 * @return the name or NULL if not standalone
 */
const char*
pqalgo_get_openssl_name(int algo)
{
    PQC_DNSSEC_ALGOS* alg = val_algo_id_props(algo);
    if ((alg != NULL) && (alg->library == ALGO_OPENSSL)) {
        return alg->name;
    }
    return NULL;
}

/**
 * Check if the algorithm is a MTL mode algorithm
 * @param algo: DNSKEY algorithm.
 * @return 1 if it is and 0 if it is not
 */
uint8_t
pqalgo_is_mtl_mode_algorithm(int algo)
{
    PQC_DNSSEC_ALGOS* alg = val_algo_id_props(algo);
    if ((alg != NULL) && (alg->library == ALGO_MTLLIB)) {
        return 1;
    }
    return 0;
}

/**
 * Get the security parameter size
 * @param algo: DNSKEY algorithm.
 * @return 0 for invalid algorithm or size for a valid one
 */
uint16_t
pqalgo_get_mtl_sec_param(int algo)
{
    PQC_DNSSEC_ALGOS* alg = val_algo_id_props(algo);
    if ((alg != NULL) && (alg->library == ALGO_MTLLIB)) {
        return alg->sec_param;
    }
    return 0;
}

/**
 * Get the pqc key size
 * @param algo: DNSKEY algorithm.
 * @return 0 for invalid algorithm or size for a valid one
 */
size_t 
pqalgo_get_pqc_key_size(int algo)
{
    PQC_DNSSEC_ALGOS* alg = val_algo_id_props(algo);
    if ((alg != NULL) && (alg->library == ALGO_MTLLIB)) {
        return alg->raw_key_size;
    }
    return 0;
}

static uint16_t
pqalgo_mtl_be16(const unsigned char *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t
pqalgo_mtl_be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t
pqalgo_mtl_be64(const unsigned char *p)
{
    return ((uint64_t)pqalgo_mtl_be32(p) << 32) |
           (uint64_t)pqalgo_mtl_be32(p + 4);
}

#ifdef PQC_ALGO_MTL_ENABLED
static int
pqalgo_mtl_key_hash(const unsigned char *key, size_t keylen,
                    unsigned char out[32])
{
    if (key == NULL || keylen == 0 || out == NULL)
        return 0;
    secalgo_hash_sha256((unsigned char *)key, keylen, out);
    return 1;
}
#endif

static uint32_t
pqalgo_mtl_expected_inner_len(uint8_t algo)
{
    switch(algo) {
    case 19:  /* MTL-ML-DSA-44 */
        return 2420;
    case 110: /* MTL-ML-DSA-65 */
        return 3309;
    case 111: /* MTL-ML-DSA-87 */
        return 4627;
    case 113: /* MTL-SLH-DSA-SHAKE-128s */
        return 7856;
    default:
        return 0;
    }
}

#define PQALGO_STAT_INC(env, field) do { \
        if((env) != NULL && (env)->mesh != NULL) \
            (env)->mesh->field++; \
    } while(0)

#define PQALGO_STAT_ADD(env, field, val) do { \
        if((env) != NULL && (env)->mesh != NULL) \
            (env)->mesh->field += (val); \
    } while(0)

int
pqalgo_mtl_charge_attempt(struct module_env* env)
{
#ifdef PQC_ALGO_MTL_ENABLED
    if(env != NULL && env->mtl_vq != NULL) {
        if(env->mtl_vq->num_validation_attempts++ >
           env->cfg->val_validation_attempts)
            return 0;
    }
#else
    (void)env;
#endif
    return 1;
}

static int
pqalgo_mtl_budget_exceeded(struct module_env* env)
{
#ifdef PQC_ALGO_MTL_ENABLED
    return env != NULL && env->mtl_vq != NULL &&
        env->mtl_vq->num_validation_attempts >
        env->cfg->val_validation_attempts;
#else
    (void)env;
    return 0;
#endif
}

/**
 * Validate the draft 07 MTL signature wire structure.
 * @param sig: the RRSIG data buffer with the signature
 * @param siglen: length of the signature buffer
 * @param hash_size: MTL hash size for the algorithm
 * @param expected_inner_len: expected inner ML-DSA signature length, or 0
 * @return -1 malformed, 0 condensed signature only, 1 full signature
 */
static int
pqalgo_mtl_signature_kind(unsigned char *sig, size_t siglen,
                          uint16_t hash_size, uint32_t expected_inner_len)
{
    size_t off;
    size_t condensed_len;
    size_t tail_len;
    size_t ladder_len;
    size_t rung_off;
    size_t inner_off;
    uint16_t sib_count;
    uint16_t ladder_flags;
    uint16_t rung_count;
    uint16_t i;
    uint32_t inner_len;
    uint64_t left_index;
    uint64_t right_index;
    uint64_t prev_right = 0;
    uint64_t leaf_index;
    uint64_t rung_left;
    uint64_t rung_right;
    uint64_t expected_size;
    size_t idx_off;

    if (sig == NULL || hash_size == 0 || siglen < 2)
    {
        return -1;
    }
    /* Draft 07 condensed Flags MUST be 0x0000. */
    if (sig[0] != 0 || sig[1] != 0)
    {
        return -1;
    }
    if (siglen < 2 + 3 * (size_t)hash_size + 24 + 2)
    {
        return -1;
    }
    /* Flags (2) + SID (2*hash) + Randomizer (hash) + 3 indexes (24). */
    off = 2 + 3 * (size_t)hash_size + 24;
    idx_off = 2 + 3 * (size_t)hash_size;
    leaf_index = pqalgo_mtl_be64(sig + idx_off);
    rung_left = pqalgo_mtl_be64(sig + idx_off + 8);
    rung_right = pqalgo_mtl_be64(sig + idx_off + 16);
    sib_count = pqalgo_mtl_be16(sig + off);
    off += 2;
    if (sib_count > 64)
    {
        return -1;
    }
    if (rung_right < rung_left)
    {
        return -1;
    }
    if (sib_count == 64)
    {
        if (rung_left != 0 || rung_right != UINT64_MAX)
        {
            return -1;
        }
    }
    else
    {
        expected_size = (uint64_t)1 << sib_count;
        if (rung_right - rung_left != expected_size - 1 ||
            leaf_index < rung_left || leaf_index > rung_right)
        {
            return -1;
        }
    }
    if ((size_t)sib_count > ((size_t)-1 - off) / hash_size)
    {
        return -1;
    }
    condensed_len = off + (size_t)sib_count * hash_size;
    if (siglen < condensed_len)
    {
        return -1;
    }
    if (siglen == condensed_len)
    {
        return 0;
    }

    /* Any octets after the condensed signature MUST form exactly one ladder. */
    tail_len = siglen - condensed_len;
    if (tail_len < 2 + 2 * (size_t)hash_size + 2 + 4)
    {
        return -1;
    }
    ladder_flags = pqalgo_mtl_be16(sig + condensed_len);
    if (ladder_flags != 0)
    {
        return -1;
    }
    if (memcmp(sig + 2, sig + condensed_len + 2,
               2 * (size_t)hash_size) != 0)
    {
        return -1;
    }
    rung_count = pqalgo_mtl_be16(sig + condensed_len + 2 +
                                 2 * (size_t)hash_size);
    if (rung_count == 0)
    {
        return -1;
    }
    if ((size_t)rung_count > (((size_t)-1 - (2 + 2 * (size_t)hash_size + 2)) /
                              (16 + (size_t)hash_size)))
    {
        return -1;
    }
    ladder_len = 2 + 2 * (size_t)hash_size + 2 +
                 (size_t)rung_count * (16 + (size_t)hash_size);
    if (tail_len < ladder_len + 4)
    {
        return -1;
    }
    rung_off = condensed_len + 2 + 2 * (size_t)hash_size + 2;
    for (i = 0; i < rung_count; i++)
    {
        left_index = pqalgo_mtl_be64(sig + rung_off);
        right_index = pqalgo_mtl_be64(sig + rung_off + 8);
        if (left_index > right_index ||
            (i > 0 && left_index <= prev_right))
        {
            return -1;
        }
        prev_right = right_index;
        rung_off += 16 + (size_t)hash_size;
    }
    inner_off = condensed_len + ladder_len;
    inner_len = pqalgo_mtl_be32(sig + inner_off);
    if (inner_len == 0)
    {
        return -1;
    }
    if (expected_inner_len != 0 && inner_len != expected_inner_len)
    {
        return -1;
    }
    if ((size_t)inner_len > siglen - inner_off - 4)
    {
        return -1;
    }
    if (inner_off + 4 + (size_t)inner_len != siglen)
    {
        return -1;
    }
    return 1;
}

/**
 * Check if the draft 07 MTL signature includes a valid signed ladder.
 * @param sig: the RRSIG data buffer with the signature
 * @param siglen: length of the signature buffer
 * @param algo_id: The DNSSEC algorithm ID for this signature
 * @return 1 if a valid signed ladder follows the condensed signature, 0 otherwise
 */
uint8_t
pqalgo_verify_mtl_full_signature(unsigned char *sig, size_t siglen, uint8_t algo_id)
{
    uint16_t hash_size;
    if(!pqalgo_is_mtl_mode_algorithm(algo_id))
        return 0;
    hash_size = pqalgo_get_mtl_sec_param(algo_id);
    if(hash_size == 0)
        return 0;
    return pqalgo_mtl_signature_kind(sig, siglen, hash_size,
        pqalgo_mtl_expected_inner_len(algo_id)) == 1;
}

#ifdef PQC_ALGO_MTL_ENABLED
/**
 * Extract the Signer's Name field from an rrsig
 */
struct domain_name * pqalgo_get_rrsig_signers_name(sldns_buffer * rrsig) {
    static size_t RRSET_SIGNERSNAME_OFFSET = 18;
    struct domain_name *signer_name;
    size_t limit, pos = 0;

    if (rrsig == NULL)
        return NULL;
    limit = sldns_buffer_limit(rrsig);
    if (limit < RRSET_SIGNERSNAME_OFFSET + 1)
        return NULL;
    signer_name = malloc(sizeof(struct domain_name));
    if (signer_name == NULL)
        return NULL;
    while (RRSET_SIGNERSNAME_OFFSET + pos < limit) {
        uint8_t label_length = sldns_buffer_read_u8_at(rrsig,
            RRSET_SIGNERSNAME_OFFSET + pos);
        if (label_length == 0) {
            size_t p;
            uint8_t *labels;
            if (pos + 1 >= sizeof(signer_name->labels)) {
                free(signer_name);
                return NULL;
            }
            signer_name->length = (uint8_t)(pos + 1);
            sldns_buffer_read_at(rrsig, RRSET_SIGNERSNAME_OFFSET,
                signer_name->labels, signer_name->length);
            labels = signer_name->labels;
            p = 0;
            while (p < signer_name->length) {
                uint8_t l = labels[p++];
                uint8_t j;
                if (l == 0)
                    break;
                if (l > 63 || p + l > signer_name->length) {
                    free(signer_name);
                    return NULL;
                }
                for (j = 0; j < l; j++) {
                    if (labels[p + j] >= 'A' && labels[p + j] <= 'Z')
                        labels[p + j] = (uint8_t)(labels[p + j] + 32);
                }
                p += l;
            }
            signer_name->labels[signer_name->length] = '\0';
            return signer_name;
        }
        if (label_length > 63 ||
            pos + 1 + label_length >= sizeof(signer_name->labels)) {
            free(signer_name);
            return NULL;
        }
        pos += 1 + label_length;
    }
    free(signer_name);
    return NULL;
}

#ifdef PQC_ALGO_MTL_ENABLED
/**
 * Expand a validated condensed MTL RRSIG in the query-region RRset copy by
 * appending the exact authenticated signed ladder used by the proof.
 */
static int
pqalgo_mtl_expand_rrsig(struct module_env* env, const uint8_t* ladder,
    size_t ladder_len)
{
    struct ub_packed_rrset_key* rrset;
    struct regional* region;
    struct packed_rrset_data* d, *nd;
    size_t total, oldsize, newsize, i;
    uint8_t* p;
    uint16_t rdlen;

    if(env == NULL || ladder == NULL || ladder_len == 0 ||
       env->mtl_ladders == NULL)
        return 1;
    rrset = env->mtl_expand_rrset;
    region = env->mtl_ladder_region;
    if(rrset == NULL || region == NULL)
        return 1;
    d = (struct packed_rrset_data*)rrset->entry.data;
    if(d == NULL)
        return 0;
    total = d->count + d->rrsig_count;
    if(env->mtl_expand_sig_idx < d->count ||
       env->mtl_expand_sig_idx >= total)
        return 0;
    if(ladder_len > 65535 - (d->rr_len[env->mtl_expand_sig_idx] - 2))
        return 0;
    oldsize = packed_rrset_sizeof(d);
    newsize = oldsize + ladder_len;
    nd = (struct packed_rrset_data*)regional_alloc(region, newsize);
    if(nd == NULL)
        return 0;
    nd->ttl_add = d->ttl_add;
    nd->ttl = d->ttl;
    nd->count = d->count;
    nd->rrsig_count = d->rrsig_count;
    nd->trust = d->trust;
    nd->security = d->security;
    nd->rr_len = (size_t*)((uint8_t*)nd + sizeof(*nd));
    nd->rr_data = (uint8_t**)&nd->rr_len[total];
    nd->rr_ttl = (time_t*)&nd->rr_data[total];
    p = (uint8_t*)&nd->rr_ttl[total];
    for(i = 0; i < total; i++) {
        nd->rr_ttl[i] = d->rr_ttl[i];
        nd->rr_len[i] = d->rr_len[i];
        nd->rr_data[i] = p;
        memcpy(p, d->rr_data[i], d->rr_len[i]);
        if(i == env->mtl_expand_sig_idx) {
            memcpy(p + d->rr_len[i], ladder, ladder_len);
            nd->rr_len[i] += ladder_len;
            rdlen = (uint16_t)(nd->rr_len[i] - 2);
            p[0] = (uint8_t)(rdlen >> 8);
            p[1] = (uint8_t)(rdlen & 0xff);
        }
        p += nd->rr_len[i];
    }
    rrset->entry.data = nd;
    return 1;
}
#endif

/**
 * Verify the raw mtl signature on the rrsig (e.g. condensed sig)
 * @param sig: Pointer to the signature buffer.
 * @param sig_len: Length of the signature buffer.
 * @param rrset: Pointer to the rrset buffer with the raw sig.
 * @param key: Pointer to the key buffer.
 * @param keylen: Length of the key buffer.
 * @param algo: Algorithm used to sign the rrsig.
 * @param env: The module environment the quere is running in.
 * @return LDNS_STATUS_OK if it verifies and error code if not
 */
uint8_t
pqalgo_verify_rrsig_mtl_raw(unsigned char *sig, size_t siglen,
                            sldns_buffer *rrset, unsigned char *key,
                            size_t keylen, uint8_t algo, struct module_env *env)
{
    MTLLIB_CTX *mtl_ctx = NULL;
    SERIESID sid;
    MTLLIB_BUFFER* auth_buffer = NULL;
    MTLLIB_STATUS result = MTLLIB_OK;
    MTLLIB_BUFFER* pubkey = NULL;
    MTLLIB_BUFFER* rrset_buff = NULL;
    MTLLIB_BUFFER* matched = NULL;
    struct domain_name *signer_name = NULL;
    unsigned char key_hash[32];
    uint16_t hash_size;
    uint32_t expected_inner_len;
    int kind, cached, attempted = 0;
    int candidates = 0;

    if ((sig == NULL) || (siglen == 0) || (rrset == NULL) ||
        (key == NULL) || (keylen == 0) || (env == NULL) ||
        (!pqalgo_is_mtl_mode_algorithm(algo)))
    {
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    PQC_DNSSEC_ALGOS* alg = val_algo_id_props(algo);
    if(alg == NULL) {
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    hash_size = pqalgo_get_mtl_sec_param(algo);
    if(hash_size == 0) {
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    expected_inner_len = pqalgo_mtl_expected_inner_len(algo);
    kind = pqalgo_mtl_signature_kind(sig, siglen, hash_size,
        expected_inner_len);
    if (kind < 0) {
        PQALGO_STAT_INC(env, mtl_parse_reject);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    if (!pqalgo_mtl_key_hash(key, keylen, key_hash))
        return LDNS_STATUS_CRYPTO_BOGUS;

    if (mtllib_buffer_initialize(&auth_buffer, siglen, sig) != MTLLIB_OK)
        return LDNS_STATUS_MEM_ERR;
    if (mtllib_sig_buffer_get_sid(auth_buffer, hash_size, &sid) != MTLLIB_OK) {
        mtllib_buffer_free(auth_buffer);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    if (mtllib_buffer_initialize(&pubkey, keylen, key) != MTLLIB_OK) {
        mtllib_buffer_free(auth_buffer);
        return LDNS_STATUS_MEM_ERR;
    }
    if (mtllib_pubkey_from_buffer(alg->name, &mtl_ctx, pubkey, sid.id) != MTLLIB_OK) {
        mtllib_buffer_free(pubkey);
        mtllib_buffer_free(auth_buffer);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    mtllib_buffer_free(pubkey);

    signer_name = pqalgo_get_rrsig_signers_name(rrset);
    if (signer_name == NULL) {
        mtllib_key_free(mtl_ctx);
        mtllib_buffer_free(auth_buffer);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    if (mtllib_buffer_initialize(&rrset_buff, sldns_buffer_limit(rrset),
            sldns_buffer_begin(rrset)) != MTLLIB_OK) {
        mtllib_key_free(mtl_ctx);
        mtllib_buffer_free(auth_buffer);
        free(signer_name);
        return LDNS_STATUS_MEM_ERR;
    }

    {
        const uint8_t* matched_data = NULL;
        size_t matched_len = 0;
        if (env->mtl_ladders != NULL &&
            ladder_local_verify_condensed(env->mtl_ladders, &sid, signer_name,
                key_hash, mtl_ctx, rrset_buff, auth_buffer, &candidates, env,
                &matched_data, &matched_len)) {
            if (candidates > 0) {
                PQALGO_STAT_ADD(env, mtl_proof_verify, candidates);
                PQALGO_STAT_ADD(env, mtl_condensed_candidates, candidates);
            }
            if(kind == 0 && !pqalgo_mtl_expand_rrsig(env, matched_data,
                    matched_len)) {
                mtllib_buffer_free(rrset_buff);
                mtllib_buffer_free(auth_buffer);
                mtllib_key_free(mtl_ctx);
                free(signer_name);
                return LDNS_STATUS_MEM_ERR;
            }
            mtllib_buffer_free(rrset_buff);
            mtllib_buffer_free(auth_buffer);
            mtllib_key_free(mtl_ctx);
            free(signer_name);
            return LDNS_STATUS_OK;
        }
    }
    if (candidates > 0) {
        PQALGO_STAT_ADD(env, mtl_proof_verify, candidates);
        PQALGO_STAT_ADD(env, mtl_condensed_candidates, candidates);
    }
    if(pqalgo_mtl_budget_exceeded(env)) {
        mtllib_buffer_free(rrset_buff);
        mtllib_buffer_free(auth_buffer);
        mtllib_key_free(mtl_ctx);
        free(signer_name);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    cached = ladder_cache_verify_condensed(env->ladder_cache, &sid, hash_size,
        signer_name, key_hash, mtl_ctx, rrset_buff, auth_buffer, &matched,
        &attempted, env);
    if (attempted > 0) {
        PQALGO_STAT_ADD(env, mtl_proof_verify, attempted);
        PQALGO_STAT_ADD(env, mtl_condensed_candidates, attempted);
    }
    if (cached == 1) {
        if (matched != NULL) {
            if(kind == 0 && !pqalgo_mtl_expand_rrsig(env,
                    matched->buffer_data, matched->buffer_position)) {
                mtllib_buffer_free(matched);
                mtllib_buffer_free(rrset_buff);
                mtllib_buffer_free(auth_buffer);
                mtllib_key_free(mtl_ctx);
                free(signer_name);
                return LDNS_STATUS_MEM_ERR;
            }
            if (env->mtl_ladders != NULL && env->mtl_ladder_region != NULL)
                ladder_local_add(env->mtl_ladders, env->mtl_ladder_region,
                    matched, hash_size, signer_name, key_hash);
            mtllib_buffer_free(matched);
        }
        mtllib_buffer_free(rrset_buff);
        mtllib_buffer_free(auth_buffer);
        mtllib_key_free(mtl_ctx);
        free(signer_name);
        return LDNS_STATUS_OK;
    }
    if(pqalgo_mtl_budget_exceeded(env)) {
        mtllib_buffer_free(rrset_buff);
        mtllib_buffer_free(auth_buffer);
        mtllib_key_free(mtl_ctx);
        free(signer_name);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    if (cached < 0 && kind == 0) {
        PQALGO_STAT_INC(env, mtl_condensed_fail);
        mtllib_buffer_free(rrset_buff);
        mtllib_buffer_free(auth_buffer);
        mtllib_key_free(mtl_ctx);
        free(signer_name);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    if (kind == 0) {
        mtllib_buffer_free(rrset_buff);
        mtllib_buffer_free(auth_buffer);
        mtllib_key_free(mtl_ctx);
        free(signer_name);
        return LDNS_STATUS_CRYPTO_EXTEND;
    }

    /* Full signature whose tail was not already authenticated: verify the
     * embedded signed ladder and proof together. */
    if(!pqalgo_mtl_charge_attempt(env)) {
        mtllib_buffer_free(rrset_buff);
        mtllib_buffer_free(auth_buffer);
        mtllib_key_free(mtl_ctx);
        free(signer_name);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    PQALGO_STAT_INC(env, mtl_proof_verify);
    PQALGO_STAT_INC(env, mtl_ladder_inner);
    result = mtllib_verify(mtl_ctx, rrset_buff, auth_buffer, NULL, NULL);
    if(result != MTLLIB_OK && result != MTLLIB_OK_VALIDATED_LADDER)
        PQALGO_STAT_INC(env, mtl_ladder_inner_fail);

    mtllib_buffer_free(rrset_buff);
    mtllib_buffer_free(auth_buffer);
    mtllib_key_free(mtl_ctx);
    free(signer_name);

    if (result == MTLLIB_NO_LADDER) {
        return LDNS_STATUS_CRYPTO_EXTEND;
    } else if ((result == MTLLIB_OK) || (result == MTLLIB_OK_VALIDATED_LADDER)) {
        return LDNS_STATUS_OK;
    }
    return LDNS_STATUS_CRYPTO_BOGUS;
}
#else /* !PQC_ALGO_MTL_ENABLED */
uint8_t
pqalgo_verify_rrsig_mtl_raw(unsigned char *sig, size_t siglen,
                            sldns_buffer *rrset, unsigned char *key,
                            size_t keylen, uint8_t algo, struct module_env *env)
{
    (void)sig; (void)siglen; (void)rrset; (void)key;
    (void)keylen; (void)algo; (void)env;
    return LDNS_STATUS_CRYPTO_BOGUS;
}

struct domain_name *
pqalgo_get_rrsig_signers_name(sldns_buffer *rrsig)
{
    (void)rrsig;
    return NULL;
}
#endif /* PQC_ALGO_MTL_ENABLED */

/**
 * Verify the mtl ladder with the underlying signature
 * @param sig: Pointer to the signature buffer.
 * @param sig_len: Length of the signature buffer.
 * @param key: Pointer to the key buffer.
 * @param keylen: Length of the key buffer.
 * @param algo: Algorithm used to sign the rrsig.
 * @param env: The module environment the quere is running in.
 * @return LDNS_STATUS_OK if it verifies and error code if not
 */
#ifdef PQC_ALGO_MTL_ENABLED
uint8_t
pqalgo_verify_rrsig_mtl_ladder(unsigned char *sig, size_t siglen,
                               unsigned char *key, size_t keylen,
                               uint8_t algo, struct module_env *env,
                               struct domain_name *signer_name)
{
    MTLLIB_CTX *mtl_ctx = NULL;
    size_t condensed_len = 0;
    SERIESID sid;
    MTLLIB_BUFFER* auth_buffer = NULL;
    MTLLIB_BUFFER* ladder_buffer = NULL;
    MTLLIB_BUFFER* key_buffer = NULL;
    unsigned char key_hash[32];
    uint16_t hash_size;
    uint32_t expected_inner_len;

    if ((sig == NULL) || (siglen == 0) ||
        (key == NULL) || (keylen == 0) || (signer_name == NULL) ||
        (env == NULL) || (!pqalgo_is_mtl_mode_algorithm(algo)))
    {
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    PQC_DNSSEC_ALGOS* alg = val_algo_id_props(algo);
    if(alg == NULL) {
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    hash_size = pqalgo_get_mtl_sec_param(algo);
    if(hash_size == 0) {
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    expected_inner_len = pqalgo_mtl_expected_inner_len(algo);
    if (pqalgo_mtl_signature_kind(sig, siglen, hash_size,
            expected_inner_len) != 1) {
        PQALGO_STAT_INC(env, mtl_parse_reject);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    PQALGO_STAT_INC(env, mtl_ladder_full);
    if (!pqalgo_mtl_key_hash(key, keylen, key_hash)) {
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    if (mtllib_buffer_initialize(&auth_buffer, siglen, sig) != MTLLIB_OK) {
        return LDNS_STATUS_MEM_ERR;
    }
    auth_buffer->buffer_position = siglen;
    if (mtllib_sig_buffer_get_sid(auth_buffer, hash_size, &sid) != MTLLIB_OK) {
        mtllib_buffer_free(auth_buffer);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    if (mtllib_buffer_initialize(&key_buffer, keylen, key) != MTLLIB_OK) {
        mtllib_buffer_free(auth_buffer);
        return LDNS_STATUS_MEM_ERR;
    }
    if (mtllib_pubkey_from_buffer(alg->name, &mtl_ctx, key_buffer, sid.id) != MTLLIB_OK)
    {
        mtllib_buffer_free(key_buffer);
        mtllib_buffer_free(auth_buffer);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    mtllib_buffer_free(key_buffer);

    condensed_len = mtllib_sig_buffer_condensed_sig_len(auth_buffer, hash_size);
    if(condensed_len == 0 || condensed_len >= siglen) {
        mtllib_key_free(mtl_ctx);
        mtllib_buffer_free(auth_buffer);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    mtllib_buffer_free(auth_buffer);

    if (mtllib_buffer_initialize(&ladder_buffer, siglen-condensed_len,
            &sig[condensed_len]) != MTLLIB_OK) {
        mtllib_key_free(mtl_ctx);
        return LDNS_STATUS_MEM_ERR;
    }

    if (ladder_cache_ladder_exists(env->ladder_cache, ladder_buffer,
            hash_size, signer_name, key_hash) ||
        (env->mtl_ladders != NULL &&
         ladder_local_exists(env->mtl_ladders, ladder_buffer, hash_size,
            signer_name, key_hash))) {
        PQALGO_STAT_INC(env, mtl_ladder_cached);
        if (env->mtl_ladders != NULL && env->mtl_ladder_region != NULL)
            ladder_local_add(env->mtl_ladders, env->mtl_ladder_region,
                ladder_buffer, hash_size, signer_name, key_hash);
        mtllib_key_free(mtl_ctx);
        mtllib_buffer_free(ladder_buffer);
        return LDNS_STATUS_OK;
    }

    if(!pqalgo_mtl_charge_attempt(env)) {
        mtllib_buffer_free(ladder_buffer);
        mtllib_key_free(mtl_ctx);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }
    PQALGO_STAT_INC(env, mtl_ladder_inner);
    if(mtllib_verify_signed_ladder(mtl_ctx, ladder_buffer) != MTLLIB_OK) {
        PQALGO_STAT_INC(env, mtl_ladder_inner_fail);
        mtllib_buffer_free(ladder_buffer);
        mtllib_key_free(mtl_ctx);
        return LDNS_STATUS_CRYPTO_BOGUS;
    }

    ladder_cache_update(env->ladder_cache, ladder_buffer, hash_size,
        signer_name, key_hash);
    if (env->mtl_ladders != NULL && env->mtl_ladder_region != NULL)
        ladder_local_add(env->mtl_ladders, env->mtl_ladder_region,
            ladder_buffer, hash_size, signer_name, key_hash);
    mtllib_buffer_free(ladder_buffer);
    mtllib_key_free(mtl_ctx);

    return LDNS_STATUS_OK;
}
#else /* !PQC_ALGO_MTL_ENABLED */
uint8_t
pqalgo_verify_rrsig_mtl_ladder(unsigned char *sig, size_t siglen,
                               unsigned char *key, size_t keylen,
                               uint8_t algo, struct module_env *env,
                               struct domain_name *signer_name)
{
    (void)sig; (void)siglen; (void)key; (void)keylen;
    (void)algo; (void)env; (void)signer_name;
    return LDNS_STATUS_CRYPTO_BOGUS;
}
#endif /* PQC_ALGO_MTL_ENABLED */


/**
 * Verify the mtl signature (full, condensed, both)
 * @param buf: The rrsig buffer with the signature in it
 * @param sig: Pointer to the signature buffer.
 * @param sig_len: Length of the signature buffer.
 * @param key: Pointer to the signature buffer.
 * @param keylen: Length of the signature buffer.
 * @param algo: Algorithm used to sign the rrsig.
 * @param env: The module environment the quere is running in.
 * @return sec_status_secure if it verifies,
 *         sec_status_bogus if failed validatiion
 */
uint8_t pqalgo_verify_rrsig(sldns_buffer *buf, unsigned char *sig,
                            size_t siglen, unsigned char *key,
                            size_t keylen, uint8_t algo,
                            struct module_env *env)
{
    uint8_t status;
    struct domain_name *signer_name;

    if ((buf == NULL) || (sig == NULL) || (siglen == 0) ||
        (key == NULL) || (keylen == 0) || (env == NULL))
    {
        return sec_status_bogus;
    }

    if (pqalgo_is_mtl_mode_algorithm(algo))
    {
        #ifdef PQC_ALGO_MTL_ENABLED
            uint16_t hash_size = pqalgo_get_mtl_sec_param(algo);
            uint32_t expected_inner_len = pqalgo_mtl_expected_inner_len(algo);
            int sig_kind;
            if (hash_size == 0)
                return sec_status_bogus;
            sig_kind = pqalgo_mtl_signature_kind(sig, siglen, hash_size,
                expected_inner_len);
            if (sig_kind < 0)
            {
                PQALGO_STAT_INC(env, mtl_parse_reject);
                log_info("MTL signature (%d) - Draft 07 signature format invalid, signature BOGUS.", algo);
                return sec_status_bogus;
            }
            if (sig_kind == 1)
            {
                signer_name = pqalgo_get_rrsig_signers_name(buf);
                if (signer_name == NULL)
                {
                    log_info("MTL signature (%d) - malformed RRSIG signer name.", algo);
                    return sec_status_bogus;
                }
                if (pqalgo_verify_rrsig_mtl_ladder(sig, siglen, key,
                                                keylen, algo, env, signer_name) != LDNS_STATUS_OK)
                {
                    log_info("MTL signature (%d) - Full Signature Verification FAILED!", algo);
                    free(signer_name);
                    return sec_status_bogus;
                }
                log_info("MTL signature (%d) - Full Signature Verification SUCCESS!", algo);
                free(signer_name);
            }
            else
            {
                PQALGO_STAT_INC(env, mtl_condensed_verify);
                log_info("MTL signature (%d) - No Full Signature", algo);
            }

            status = pqalgo_verify_rrsig_mtl_raw(sig, siglen, buf,
                                                    key, keylen, algo, env);

            if (status == LDNS_STATUS_CRYPTO_EXTEND)
            {
                log_info("MTL signature (%d) - Condensed Signature needs full ladder.", algo);
                return sec_status_bogus;
            }
            if (status != LDNS_STATUS_OK)
            {
                log_info("MTL signature (%d) - Condensed Signature Verification FAILED, signature BOGUS.", algo);
                return sec_status_bogus;
            }
            else
            {
                log_info("MTL signature (%d) - Condensed Signature Verification SUCCESS!", algo);
            }
            return sec_status_secure;
        #else
            log_info("ERROR - MTL signatures are not enabled!");
            return sec_status_bogus;
        #endif
    }
    else
    {
        log_info("ERROR unrecognized signatures algorithm %d", algo);
    }

    return sec_status_bogus;
}


static uint16_t
pqalgo_dnskey_keytag(const uint8_t* rdata, size_t rdata_len)
{
    uint32_t ac = 0;
    size_t i;
    for(i = 0; i < rdata_len; i++) {
        if((i & 1) != 0)
            ac += rdata[i];
        else
            ac += ((uint32_t)rdata[i]) << 8;
    }
    ac += (ac >> 16) & 0xffff;
    return (uint16_t)(ac & 0xffff);
}

static int
pqalgo_dname_from_wire(const uint8_t* wire, size_t max_len,
    struct domain_name* out)
{
    size_t pos = 0;
    if(wire == NULL || out == NULL || max_len == 0)
        return 0;
    while(pos < max_len) {
        uint8_t l = wire[pos];
        if(l == 0) {
            if(pos + 1 >= sizeof(out->labels))
                return 0;
            memcpy(out->labels, wire, pos + 1);
            out->length = (uint8_t)(pos + 1);
            out->labels[out->length] = '\0';
            /* Lowercase only label data bytes, not length octets. */
            pos = 0;
            while(pos < out->length) {
                uint8_t ll = out->labels[pos++];
                uint8_t j;
                if(ll == 0)
                    break;
                if(ll > 63 || pos + ll > out->length)
                    return 0;
                for(j = 0; j < ll; j++) {
                    if(out->labels[pos + j] >= 'A' &&
                       out->labels[pos + j] <= 'Z')
                        out->labels[pos + j] = (uint8_t)(out->labels[pos + j] + 32);
                }
                pos += ll;
            }
            return 1;
        }
        if(l > 63 || pos + 1 + l > max_len ||
           pos + 1 + l >= sizeof(out->labels))
            return 0;
        pos += 1 + l;
    }
    return 0;
}

/**
 * Pre-authenticate full MTL signed ladders in a response message before
 * RRset validation.  This makes condensed signatures independent of RRSIG
 * order and keeps authenticated ladders in the query region independently of
 * global ladder cache eviction.
 */
void
pqalgo_mtl_preverify_message(struct module_env* env, struct reply_info* rep,
    struct key_entry_key* key_entry, struct regional* region,
    struct val_qstate* vq)
{
#ifdef PQC_ALGO_MTL_ENABLED
    struct key_entry_data* kd;
    struct packed_rrset_data* dnskey;
    size_t i, j;
    int has_condensed = 0;
    int any_mtl = 0;
    int overflow_sids = 0;
    int budget_stop = 0;
    size_t nsids = 0;
    struct { uint8_t id[64]; size_t len; } condensed_sids[8];
    size_t attempted = 0;

    if(env == NULL || rep == NULL || key_entry == NULL || region == NULL ||
       !key_entry_isgood(key_entry))
        return;
    kd = (struct key_entry_data*)key_entry->entry.data;
    if(kd == NULL || kd->rrset_data == NULL || key_entry->name == NULL ||
       kd->rrset_type != LDNS_RR_TYPE_DNSKEY)
        return;
    dnskey = kd->rrset_data;

    /* Check whether the message contains an MTL condensed signature. */
    for(i = 0; i < rep->rrset_count; i++) {
        struct ub_packed_rrset_key* rk = rep->rrsets[i];
        struct packed_rrset_data* d;
        if(rk == NULL || (d = (struct packed_rrset_data*)rk->entry.data) == NULL)
            continue;
        for(j = d->count; j < d->count + d->rrsig_count; j++) {
            uint8_t* rd = d->rr_data[j];
            size_t len = d->rr_len[j];
            uint8_t algo;
            size_t dname_len, siglen;
            uint8_t* sig;
            uint16_t hash_size;
            int kind;
            if(len < 20 || rd == NULL)
                continue;
            algo = rd[4];
            if(!pqalgo_is_mtl_mode_algorithm(algo))
                continue;
            any_mtl = 1;
            dname_len = dname_valid(rd + 20, len - 20);
            if(dname_len == 0 || 20 + dname_len >= len)
                continue;
            sig = rd + 20 + dname_len;
            siglen = len - 20 - dname_len;
            hash_size = pqalgo_get_mtl_sec_param(algo);
            if(hash_size == 0)
                continue;
            kind = pqalgo_mtl_signature_kind(sig, siglen, hash_size,
                pqalgo_mtl_expected_inner_len(algo));
            if(kind == 0) {
                size_t sid_len = 2 * (size_t)hash_size;
                size_t k;
                has_condensed = 1;
                for(k = 0; k < nsids; k++) {
                    if(condensed_sids[k].len == sid_len &&
                       memcmp(condensed_sids[k].id, sig + 2, sid_len) == 0)
                        break;
                }
                if(k == nsids) {
                    if(nsids < sizeof(condensed_sids) /
                        sizeof(condensed_sids[0]) && sid_len <= 64) {
                        memcpy(condensed_sids[nsids].id, sig + 2, sid_len);
                        condensed_sids[nsids].len = sid_len;
                        nsids++;
                    } else {
                        overflow_sids = 1;
                    }
                }
            }
        }
    }
    if(!any_mtl || !has_condensed)
        return;
    if(env->mtl_ladders == NULL)
        return;
    PQALGO_STAT_INC(env, mtl_preverify_scan);

    /* Authenticate full signed ladders against the trusted DNSKEY set. */
    for(i = 0; i < rep->rrset_count; i++) {
        struct ub_packed_rrset_key* rk = rep->rrsets[i];
        struct packed_rrset_data* d;
        if(rk == NULL || (d = (struct packed_rrset_data*)rk->entry.data) == NULL)
            continue;
        for(j = d->count; j < d->count + d->rrsig_count; j++) {
            uint8_t* rd = d->rr_data[j];
            size_t len = d->rr_len[j];
            uint8_t algo;
            size_t dname_len, siglen;
            uint8_t* sig;
            uint16_t hash_size, keytag;
            uint32_t expected_inner_len;
            struct domain_name signer_name;
            size_t k;
            if(len < 20 || rd == NULL)
                continue;
            algo = rd[4];
            if(!pqalgo_is_mtl_mode_algorithm(algo))
                continue;
            dname_len = dname_valid(rd + 20, len - 20);
            if(dname_len == 0 || 20 + dname_len >= len)
                continue;
            if(query_dname_compare(rd + 20, key_entry->name) != 0)
                continue;
            sig = rd + 20 + dname_len;
            siglen = len - 20 - dname_len;
            hash_size = pqalgo_get_mtl_sec_param(algo);
            if(hash_size == 0)
                continue;
            expected_inner_len = pqalgo_mtl_expected_inner_len(algo);
            if(pqalgo_mtl_signature_kind(sig, siglen, hash_size,
                    expected_inner_len) != 1)
                continue;
            if(!overflow_sids) {
                size_t k;
                int sid_match = 0;
                size_t sid_len = 2 * (size_t)hash_size;
                for(k = 0; k < nsids; k++) {
                    if(condensed_sids[k].len == sid_len &&
                       memcmp(condensed_sids[k].id, sig + 2, sid_len) == 0) {
                        sid_match = 1;
                        break;
                    }
                }
                if(!sid_match)
                    continue;
            }
            if(pqalgo_mtl_budget_exceeded(env)) {
                budget_stop = 1;
                break;
            }
            attempted++;
            if(attempted > 16)
                break;
            PQALGO_STAT_INC(env, mtl_preverify_carriers);
            if(!pqalgo_dname_from_wire(rd + 20, len - 20, &signer_name))
                continue;
            keytag = (uint16_t)(((uint16_t)rd[18] << 8) | rd[19]);
            for(k = 0; k < dnskey->count; k++) {
                uint8_t* krd = dnskey->rr_data[k];
                size_t klen = dnskey->rr_len[k];
                uint16_t kt;
                if(klen < 6 || krd == NULL || krd[4] != LDNS_DNSSEC_KEYPROTO ||
                   krd[5] != algo)
                    continue;
                kt = pqalgo_dnskey_keytag(krd + 2, klen - 2);
                if(kt != keytag)
                    continue;
                PQALGO_STAT_INC(env, mtl_preverify_candidates);
                if(pqalgo_verify_rrsig_mtl_ladder(sig, siglen, krd + 6,
                        klen - 6, algo, env, &signer_name) == LDNS_STATUS_OK) {
                    break;
                }
                if(pqalgo_mtl_budget_exceeded(env)) {
                    budget_stop = 1;
                    break;
                }
            }
            if(budget_stop)
                break;
        }
        if(budget_stop)
            break;
    }
#else
    (void)env; (void)rep; (void)key_entry; (void)region; (void)vq;
#endif
}
