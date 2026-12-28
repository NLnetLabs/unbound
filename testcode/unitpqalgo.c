/*
 * testcode/unitpqalgo.c - MTL PQC Algorithm function tests.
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
 * unit test for post-quantum zone verification.
 */
#include "config.h"
#include "services/authzone.h"
#include "testcode/unitmain.h"
#include "util/alloc.h"
#include "util/regional.h"
#include "util/net_help.h"
#include "util/config_file.h"
#include "util/data/msgreply.h"
#include "services/cache/dns.h"
#include "services/cache/ladder.h"
#include "sldns/str2wire.h"
#include "sldns/wire2str.h"
#include "sldns/sbuffer.h"
#include "sldns/rrdef.h"
#include "sldns/keyraw.h"

#include "unitpqalgo_mtl_sig.h"
#include "unitpqalgo_dup_ladder.h"

#include "util/data/packed_rrset.h"
#include "validator/val_pqalgo.h"
#include "validator/val_secalgo.h"
#include "validator/val_pqc_algo.h"
#include "validator/validator.h"

#ifdef PQC_ALGO_MTL_ENABLED
/**
 * Create the worker/daemon environment for the test
 */
static void *
test_setup_test_env(void)
{
    struct module_env *env = NULL;

    env = calloc(1, sizeof(struct module_env));

    env->ladder_cache = NULL;
    env->cfg = config_create();
    env->ladder_cache = ladder_cache_adjust(env->ladder_cache,
                                            env->cfg);
    unit_assert(env->ladder_cache != NULL);

    return env;
}

/**
 * Clean up the worker/daemon environment for the test
 */
static void
test_setup_test_env_free(struct module_env *env)
{
    ladder_cache_delete(env->ladder_cache);
    config_delete(env->cfg);
    free(env);
}

/**
 * Test converting bytes to 32 bit uint
 */
static void
test_pq_key_hash(const unsigned char *key, size_t keylen, unsigned char out[32])
{
    memset(out, 0, 32);
    secalgo_hash_sha256((unsigned char *)key, keylen, out);
}

static void
test_bytes_to_uint32(void)
{
    uint32_t test_value_1 = 0x97481620;
    uint32_t test_value_2 = 0x7531;
    uint32_t test_value_3 = 0x1;
    uint32_t result;
    uint8_t buffer_1[] = {0x97, 0x48, 0x16, 0x20};
    uint8_t buffer_2[] = {0x00, 0x00, 0x75, 0x31};
    uint8_t buffer_3[] = {0x00, 0x00, 0x00, 0x01};
    const size_t result_bytes = 4;

    unit_assert(bytes_to_uint32(&buffer_1[0], &result) == result_bytes);
    unit_assert(result == test_value_1);
    unit_assert(bytes_to_uint32(&buffer_2[0], &result) == result_bytes);
    unit_assert(result == test_value_2);
    unit_assert(bytes_to_uint32(&buffer_3[0], &result) == result_bytes);
    unit_assert(result == test_value_3);
    unit_assert(bytes_to_uint32(NULL, &result) == 0);
    unit_assert(bytes_to_uint32(&buffer_3[0], NULL) == 0);
}

#endif /* PQC_ALGO_MTL_ENABLED */

/**
 * Test validation of post quantum algorithm IDs
 */
static void
test_pqalgo_is_post_quantum_algorithm(void)
{
    extern PQC_DNSSEC_ALGOS unbound_pqc_val_algos[];

    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_RSAMD5) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_DH) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_DSA) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_ECC) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_RSASHA1) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_DSA_NSEC3) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_RSASHA1_NSEC3) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_RSASHA256) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_RSASHA512) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_ECC_GOST) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_ECDSAP256SHA256) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_ECDSAP384SHA384) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_ED25519) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_ED448) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_INDIRECT) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_PRIVATEDNS) == 0);
    unit_assert(pqalgo_is_post_quantum_algorithm(LDNS_PRIVATEOID) == 0);

    size_t algo_idx = 0;
    while (unbound_pqc_val_algos[algo_idx].name != NULL)
    {
        if(unbound_pqc_val_algos[algo_idx].enabled == ENABLED) {
            unit_assert(pqalgo_is_post_quantum_algorithm(unbound_pqc_val_algos[algo_idx].number) == 1);                    
        } else {
            unit_assert(pqalgo_is_post_quantum_algorithm(unbound_pqc_val_algos[algo_idx].number) == 0);        
        }
        algo_idx++;
    }
}

/**
 * Test validation of MTL signature algorithm IDs
 */
static void
test_pqalgo_is_mtl_mode_algorithm(void)
{
    extern PQC_DNSSEC_ALGOS unbound_pqc_val_algos[];

    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_RSAMD5) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_DH) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_DSA) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_ECC) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_RSASHA1) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_DSA_NSEC3) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_RSASHA1_NSEC3) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_RSASHA256) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_RSASHA512) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_ECC_GOST) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_ECDSAP256SHA256) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_ECDSAP384SHA384) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_ED25519) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_ED448) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_INDIRECT) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_PRIVATEDNS) == 0);
    unit_assert(pqalgo_is_mtl_mode_algorithm(LDNS_PRIVATEOID) == 0);

    size_t algo_idx = 0;
    while (unbound_pqc_val_algos[algo_idx].name != NULL)
    {
        if((unbound_pqc_val_algos[algo_idx].enabled == ENABLED)  && (unbound_pqc_val_algos[algo_idx].library == ALGO_MTLLIB)) {
            unit_assert(pqalgo_is_mtl_mode_algorithm(unbound_pqc_val_algos[algo_idx].number) == 1);                    
        } else {
            unit_assert(pqalgo_is_mtl_mode_algorithm(unbound_pqc_val_algos[algo_idx].number) == 0);        
        }
        algo_idx++;
    }    
}

/**
 * Test the helper that indicates if a signature is a full signature
 */
static void
test_pqalgo_verify_mtl_full_signature()
{
    uint8_t bad_flags[] = {0x00, 0x01, 0x00};

    unit_assert(pqalgo_verify_mtl_full_signature(&pqctest_full_sig_buffer[0],
        pqctest_full_sig_buffer_len, 19) == 1);
    unit_assert(pqalgo_verify_mtl_full_signature(&pqctest_condensed_sig_buffer[0],
        pqctest_condensed_sig_buffer_len, 19) == 0);
    unit_assert(pqalgo_verify_mtl_full_signature(bad_flags, sizeof(bad_flags), 19) == 0);
}

#ifdef PQC_ALGO_MTL_ENABLED
/**
 * Test the PQ MTL condensed signature function
 */
static void
test_pqalgo_verify_rrsig_mtl_raw()
{
    size_t hash_size = 16;
    sldns_buffer *message;
    struct module_env *env = test_setup_test_env();
    struct domain_name signer_name;
    char labels[] = {7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);

    // Setup a test ladder to verify the signature with
    MTLLIB_BUFFER *test_pqctest_ladder_buffer = NULL;
    unsigned char key_hash[32];
    test_pq_key_hash(&pqctest_pubkey_buffer[0], pqctest_pubkey_buffer_len, key_hash);
    mtllib_buffer_initialize(&test_pqctest_ladder_buffer, pqctest_ladder_buffer_len, pqctest_ladder_buffer);

    // Initalize the ladder cache
    unit_assert(ladder_cache_update(env->ladder_cache, test_pqctest_ladder_buffer, hash_size, &signer_name, key_hash) == 1);
    mtllib_buffer_free(test_pqctest_ladder_buffer);

    // Setup the signature buffer
    message = sldns_buffer_new(pqctest_message_buffer_len);
    sldns_buffer_write(message, &pqctest_message_buffer[0], pqctest_message_buffer_len);

    // Get the algorithm properties including ID
    PQC_DNSSEC_ALGOS* alg = val_algo_props("MTL-ML-DSA-44");
    unit_assert(alg != NULL);

    // Verify the raw signature verifies with correct parameters
    // Note: This expects there is a valid ladder in cache
    unit_assert(pqalgo_verify_rrsig_mtl_raw(&pqctest_condensed_sig_buffer[0],
                                            pqctest_condensed_sig_buffer_len,
                                            message,
                                            &pqctest_pubkey_buffer[0],
                                            pqctest_pubkey_buffer_len,
                                            alg->number,
                                            env) == LDNS_STATUS_OK);

    // Test with bad parameters
    unit_assert(pqalgo_verify_rrsig_mtl_raw(NULL,
                                            pqctest_condensed_sig_buffer_len,
                                            message,
                                            &pqctest_pubkey_buffer[0],
                                            pqctest_pubkey_buffer_len,
                                            alg->number,
                                            env) == LDNS_STATUS_CRYPTO_BOGUS);
    unit_assert(pqalgo_verify_rrsig_mtl_raw(&pqctest_condensed_sig_buffer[0],
                                            0,
                                            message,
                                            &pqctest_pubkey_buffer[0],
                                            pqctest_pubkey_buffer_len,
                                            alg->number,
                                            env) == LDNS_STATUS_CRYPTO_BOGUS);
    unit_assert(pqalgo_verify_rrsig_mtl_raw(&pqctest_condensed_sig_buffer[0],
                                            pqctest_condensed_sig_buffer_len,
                                            NULL,
                                            &pqctest_pubkey_buffer[0],
                                            pqctest_pubkey_buffer_len,
                                            alg->number,
                                            env) == LDNS_STATUS_CRYPTO_BOGUS);
    unit_assert(pqalgo_verify_rrsig_mtl_raw(&pqctest_condensed_sig_buffer[0],
                                            pqctest_condensed_sig_buffer_len,
                                            message,
                                            NULL,
                                            pqctest_pubkey_buffer_len,
                                            alg->number,
                                            env) == LDNS_STATUS_CRYPTO_BOGUS);
    unit_assert(pqalgo_verify_rrsig_mtl_raw(&pqctest_condensed_sig_buffer[0],
                                            pqctest_condensed_sig_buffer_len,
                                            message,
                                            &pqctest_pubkey_buffer[0],
                                            0,
                                            alg->number,
                                            env) == LDNS_STATUS_CRYPTO_BOGUS);
    unit_assert(pqalgo_verify_rrsig_mtl_raw(&pqctest_condensed_sig_buffer[0],
                                            pqctest_condensed_sig_buffer_len,
                                            message,
                                            &pqctest_pubkey_buffer[0],
                                            pqctest_pubkey_buffer_len,
                                            0,
                                            env) == LDNS_STATUS_CRYPTO_BOGUS);

    // Test without a cached ladder
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_raw(&pqctest_condensed_sig_buffer[0],
                                            pqctest_condensed_sig_buffer_len,
                                            message,
                                            &pqctest_pubkey_buffer[0],
                                            pqctest_pubkey_buffer_len,
                                            alg->number,
                                            env) == LDNS_STATUS_CRYPTO_EXTEND);

    sldns_buffer_free(message);
    test_setup_test_env_free(env);
}

/**
 * Test the PQ MTL ladder signature function
 */
static void
test_pqalgo_verify_rrsig_mtl_ladder()
{
    struct module_env *env = test_setup_test_env();
    struct domain_name signer_name;
    char labels[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);


    // Get the algorithm properties including ID
    PQC_DNSSEC_ALGOS* alg = val_algo_props("MTL-ML-DSA-44");
    unit_assert(alg != NULL);
    PQC_DNSSEC_ALGOS* alg_base = val_algo_props("ML-DSA-44");
    unit_assert(alg != NULL);
    PQC_DNSSEC_ALGOS* alg_lvl5 = val_algo_props("MTL-ML-DSA-87");
    unit_assert(alg != NULL);
    PQC_DNSSEC_ALGOS* alg_sha = val_algo_props("MTL-SLH-DSA-SHAKE-128s");
    unit_assert(alg_sha != NULL);

    // Use the full signature buffer from the include as it is very large
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               pqctest_full_sig_buffer_len,
                                               &pqctest_pubkey_buffer[0],
                                               pqctest_pubkey_buffer_len,
                                               alg->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_OK);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(NULL,
                                               pqctest_full_sig_buffer_len,
                                               &pqctest_pubkey_buffer[0],
                                               pqctest_pubkey_buffer_len,
                                               alg->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               0,
                                               &pqctest_pubkey_buffer[0],
                                               pqctest_pubkey_buffer_len,
                                               alg->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               1024,
                                               &pqctest_pubkey_buffer[0],
                                               pqctest_pubkey_buffer_len,
                                               alg->number,
                                               env,
                                               &signer_name) != LDNS_STATUS_OK);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               pqctest_full_sig_buffer_len,
                                               NULL,
                                               pqctest_pubkey_buffer_len,
                                               alg->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               pqctest_full_sig_buffer_len,
                                               &pqctest_pubkey_buffer[0],
                                               0,
                                               alg->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               pqctest_full_sig_buffer_len,
                                               &pqctest_pubkey_buffer[0],
                                               16,
                                               alg->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               pqctest_full_sig_buffer_len,
                                               &pqctest_pubkey_buffer[0],
                                               pqctest_pubkey_buffer_len,
                                               alg_sha->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               pqctest_full_sig_buffer_len,
                                               &pqctest_pubkey_buffer[0],
                                               pqctest_pubkey_buffer_len,
                                               alg_base->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               pqctest_full_sig_buffer_len,
                                               &pqctest_pubkey_buffer[0],
                                               pqctest_pubkey_buffer_len,
                                               alg_lvl5->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
                                               pqctest_full_sig_buffer_len,
                                               &pqctest_bad_pubkey_buffer[0],
                                               pqctest_pubkey_buffer_len,
                                               alg->number,
                                               env,
                                               &signer_name) == LDNS_STATUS_CRYPTO_BOGUS);
    ladder_cache_clear(env->ladder_cache);
    test_setup_test_env_free(env);
}

/**
 * Test the PQ MTL signature verification function
 */
static void
test_pqalgo_verify_rrsig()
{
    sldns_buffer *sig_message = NULL;
    sldns_buffer *bad_sig_message = NULL;
    struct module_env *env = test_setup_test_env();

    // Setup the signature buffer
    sig_message = sldns_buffer_new(pqctest_message_buffer_len);
    sldns_buffer_write(sig_message, &pqctest_message_buffer[0], pqctest_message_buffer_len);
    bad_sig_message = sldns_buffer_new(pqctest_bad_message_buffer_len);
    sldns_buffer_write(bad_sig_message, &pqctest_bad_message_buffer[0], pqctest_bad_message_buffer_len);

    PQC_DNSSEC_ALGOS* alg = val_algo_props("MTL-ML-DSA-44");
    unit_assert(alg != NULL);
    PQC_DNSSEC_ALGOS* alg_sha = val_algo_props("MTL-SLH-DSA-SHAKE-128s");
    unit_assert(alg_sha != NULL);

    // Verify that a full signature works
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_full_sig_buffer[0],
                                    pqctest_full_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_secure);

    // Verify a condensed signature now that the ladder is cached
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_condensed_sig_buffer[0],
                                    pqctest_condensed_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_secure);

    // A cached ladder candidate that fails the proof is bogus, not a request
    // for another ladder.
    {
        uint8_t tampered[sizeof(pqctest_condensed_sig_buffer)];
        memcpy(tampered, pqctest_condensed_sig_buffer, sizeof(tampered));
        tampered[pqctest_condensed_sig_buffer_len - 1] ^= 0x01;
        unit_assert(pqalgo_verify_rrsig(sig_message,
                                        &tampered[1],
                                        pqctest_condensed_sig_buffer_len,
                                        &pqctest_pubkey_buffer[0],
                                        pqctest_pubkey_buffer_len,
                                        alg->number,
                                        env) == sec_status_bogus);
        unit_assert(pqalgo_verify_rrsig(sig_message,
                                        &pqctest_condensed_sig_buffer[0],
                                        pqctest_condensed_sig_buffer_len,
                                        &pqctest_pubkey_buffer[0],
                                        pqctest_pubkey_buffer_len,
                                        alg->number,
                                        env) == sec_status_secure);
    }

    // Verify a condensed signature that has no ladder (request extended query)
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_condensed_sig_buffer[0],
                                    pqctest_condensed_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_bogus);

    // Verify calls with bad parameters
    unit_assert(pqalgo_verify_rrsig(NULL,
                                    &pqctest_full_sig_buffer[0],
                                    pqctest_full_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_bogus);
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    NULL,
                                    pqctest_full_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_bogus);
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_full_sig_buffer[0],
                                    0,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_bogus);
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_full_sig_buffer[0],
                                    pqctest_full_sig_buffer_len,
                                    NULL,
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_bogus);
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_full_sig_buffer[0],
                                    pqctest_full_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    0,
                                    alg->number,
                                    env) == sec_status_bogus);
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_full_sig_buffer[0],
                                    pqctest_full_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg_sha->number,
                                    env) == sec_status_bogus);

    // Malformed draft 07 framing is rejected as bogus.
    {
        uint8_t bad[sizeof(pqctest_condensed_sig_buffer)];
        /* Nonzero condensed Flags. */
        memcpy(bad, pqctest_condensed_sig_buffer, sizeof(bad));
        bad[0] = 0x00;
        bad[1] = 0x01;
        unit_assert(pqalgo_verify_rrsig(sig_message, &bad[0],
            pqctest_condensed_sig_buffer_len,
            &pqctest_pubkey_buffer[0], pqctest_pubkey_buffer_len,
            alg->number, env) == sec_status_bogus);
        /* Sibling count above 64. */
        memcpy(bad, pqctest_condensed_sig_buffer, sizeof(bad));
        bad[74] = 0x00;
        bad[75] = 65;
        unit_assert(pqalgo_verify_rrsig(sig_message, &bad[0],
            pqctest_condensed_sig_buffer_len,
            &pqctest_pubkey_buffer[0], pqctest_pubkey_buffer_len,
            alg->number, env) == sec_status_bogus);
        /* Rung range does not match sibling count. */
        memcpy(bad, pqctest_condensed_sig_buffer, sizeof(bad));
        bad[73] = 0x01;
        unit_assert(pqalgo_verify_rrsig(sig_message, &bad[0],
            pqctest_condensed_sig_buffer_len,
            &pqctest_pubkey_buffer[0], pqctest_pubkey_buffer_len,
            alg->number, env) == sec_status_bogus);
        /* Truncated condensed signature. */
        unit_assert(pqalgo_verify_rrsig(sig_message,
            &pqctest_condensed_sig_buffer[0],
            pqctest_condensed_sig_buffer_len - 1,
            &pqctest_pubkey_buffer[0], pqctest_pubkey_buffer_len,
            alg->number, env) == sec_status_bogus);
    }

    // Verify with a bad key
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_full_sig_buffer[0],
                                    pqctest_full_sig_buffer_len,
                                    &pqctest_bad_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_bogus);
    // A cached ladder is bound to the exact public key that authenticated it.
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_full_sig_buffer[0],
                                    pqctest_full_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_secure);
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_condensed_sig_buffer[0],
                                    pqctest_condensed_sig_buffer_len,
                                    &pqctest_bad_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_bogus);
    unit_assert(pqalgo_verify_rrsig(sig_message,
                                    &pqctest_condensed_sig_buffer[0],
                                    pqctest_condensed_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_secure);
    // A cached ladder for one signer does not authenticate another signer.
    unit_assert(pqalgo_verify_rrsig(bad_sig_message,
                                    &pqctest_bad_condensed_sig_buffer[0],
                                    pqctest_bad_condensed_sig_buffer_len,
                                    &pqctest_pubkey_buffer[0],
                                    pqctest_pubkey_buffer_len,
                                    alg->number,
                                    env) == sec_status_bogus);


    sldns_buffer_free(sig_message);
    test_setup_test_env_free(env);
}

/**
 * A query-local ladder authenticates condensed signatures after the global
 * ladder cache is cleared (cache eviction independence).
 */
static void
test_pqalgo_local_ladder_cache(void)
{
    struct module_env* env = test_setup_test_env();
    struct regional* region = regional_create();
    struct mtl_ladder_list list;
    struct domain_name signer_name;
    char labels[] = {7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    sldns_buffer* sig_message;
    PQC_DNSSEC_ALGOS* alg = val_algo_props("MTL-ML-DSA-44");

    unit_assert(region != NULL);
    unit_assert(alg != NULL);
    memset(&list, 0, sizeof(list));
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);
    sig_message = sldns_buffer_new(pqctest_message_buffer_len);
    sldns_buffer_write(sig_message, &pqctest_message_buffer[0],
        pqctest_message_buffer_len);
    env->mtl_ladders = &list;
    env->mtl_ladder_region = region;

    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
        pqctest_full_sig_buffer_len, &pqctest_pubkey_buffer[0],
        pqctest_pubkey_buffer_len, alg->number, env, &signer_name) ==
        LDNS_STATUS_OK);
    unit_assert(list.head != NULL);
    ladder_cache_clear(env->ladder_cache);
    unit_assert(pqalgo_verify_rrsig(sig_message,
        &pqctest_condensed_sig_buffer[0],
        pqctest_condensed_sig_buffer_len,
        &pqctest_pubkey_buffer[0], pqctest_pubkey_buffer_len,
        alg->number, env) == sec_status_secure);
    unit_assert(pqalgo_verify_rrsig(sig_message,
        &pqctest_condensed_sig_buffer[0],
        pqctest_condensed_sig_buffer_len,
        &pqctest_bad_pubkey_buffer[0], pqctest_pubkey_buffer_len,
        alg->number, env) == sec_status_bogus);

    env->mtl_ladders = NULL;
    env->mtl_ladder_region = NULL;
    sldns_buffer_free(sig_message);
    regional_destroy(region);
    test_setup_test_env_free(env);
}

/** Build a minimal A RRset carrying one condensed algorithm-19 RRSIG. */
static void
test_make_condensed_rrset(struct regional* region,
    struct ub_packed_rrset_key* rrset, const uint8_t* condensed,
    size_t condensed_len)
{
    struct packed_rrset_data* d;
    size_t total = 2, len0 = 6, len1 = 2 + condensed_len, dsize;
    uint8_t* p;

    memset(rrset, 0, sizeof(*rrset));
    dsize = sizeof(struct packed_rrset_data) +
        total * sizeof(size_t) + total * sizeof(uint8_t*) +
        total * sizeof(time_t) + len0 + len1;
    d = (struct packed_rrset_data*)regional_alloc(region, dsize);
    unit_assert(d != NULL);
    memset(d, 0, dsize);
    d->count = 1;
    d->rrsig_count = 1;
    d->rr_len = (size_t*)((uint8_t*)d + sizeof(*d));
    d->rr_data = (uint8_t**)&d->rr_len[total];
    d->rr_ttl = (time_t*)&d->rr_data[total];
    p = (uint8_t*)&d->rr_ttl[total];
    d->rr_len[0] = len0;
    d->rr_data[0] = p;
    p += len0;
    d->rr_len[1] = len1;
    d->rr_data[1] = p;
    d->rr_data[1][0] = (uint8_t)((len1 - 2) >> 8);
    d->rr_data[1][1] = (uint8_t)((len1 - 2) & 0xff);
    memcpy(d->rr_data[1] + 2, condensed, condensed_len);
    rrset->entry.data = d;
}

static void
test_check_expanded_tail(struct ub_packed_rrset_key* rrset,
    size_t condensed_len, const uint8_t* tail, size_t tail_len)
{
    struct packed_rrset_data* nd =
        (struct packed_rrset_data*)rrset->entry.data;
    uint16_t rdlen;

    unit_assert(nd->rr_len[1] == 2 + condensed_len + tail_len);
    rdlen = (uint16_t)(nd->rr_len[1] - 2);
    unit_assert(nd->rr_data[1][0] == (uint8_t)(rdlen >> 8));
    unit_assert(nd->rr_data[1][1] == (uint8_t)(rdlen & 0xff));
    unit_assert(memcmp(nd->rr_data[1] + 2 + condensed_len, tail,
        tail_len) == 0);
}

/**
 * Two independently authenticated ladders share key, signer and SID but have
 * different roots; cached and query-local selection must choose the exact
 * ladder that authenticated each proof, before and after cache eviction, and
 * expand with that ladder's tail.
 */
static void
test_pqalgo_ambiguous_authenticated_ladders(void)
{
    struct module_env* env = test_setup_test_env();
    struct regional* region = regional_create();
    struct mtl_ladder_list list;
    struct domain_name signer_name;
    struct ub_packed_rrset_key rrset;
    char labels[] = {3, 'd', 'u', 'p', 5, 's', 'u', 'i', 't', 'e',
        8, 's', 'k', '8', 's', 'c', 'o', 't', 't', 4, 'l', 'o', 'v', 'e', 0};
    sldns_buffer* sig_message;
    PQC_DNSSEC_ALGOS* alg = val_algo_props("MTL-ML-DSA-44");
    size_t tail_a_len = pqctest_dup_full_a_buffer_len -
        PQCTEST_DUP_CONDENSED_A_LEN;
    size_t tail_b_len = pqctest_dup_full_b_buffer_len -
        PQCTEST_DUP_CONDENSED_B_LEN;
    const uint8_t* tail_a = &pqctest_dup_full_a_buffer[
        PQCTEST_DUP_CONDENSED_A_LEN];
    const uint8_t* tail_b = &pqctest_dup_full_b_buffer[
        PQCTEST_DUP_CONDENSED_B_LEN];

    unit_assert(region != NULL);
    unit_assert(alg != NULL);
    memset(&list, 0, sizeof(list));
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);
    sig_message = sldns_buffer_new(pqctest_dup_message_buffer_len);
    sldns_buffer_write(sig_message, &pqctest_dup_message_buffer[0],
        pqctest_dup_message_buffer_len);

    env->mtl_ladders = NULL;
    env->mtl_ladder_region = NULL;
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_dup_full_b_buffer[0],
        pqctest_dup_full_b_buffer_len, &pqctest_dup_pubkey_buffer[0],
        pqctest_dup_pubkey_buffer_len, alg->number, env, &signer_name) ==
        LDNS_STATUS_OK);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_dup_full_a_buffer[0],
        pqctest_dup_full_a_buffer_len, &pqctest_dup_pubkey_buffer[0],
        pqctest_dup_pubkey_buffer_len, alg->number, env, &signer_name) ==
        LDNS_STATUS_OK);
    unit_assert(memcmp(tail_a, tail_b, 64) != 0);
    unit_assert(tail_a_len != tail_b_len);

    /* Both exact ladders are in the global cache; each condensed proof must
     * select its own tail. */
    env->mtl_ladders = &list;
    env->mtl_ladder_region = region;
    test_make_condensed_rrset(region, &rrset,
        &pqctest_dup_full_a_buffer[0], PQCTEST_DUP_CONDENSED_A_LEN);
    env->mtl_expand_rrset = &rrset;
    env->mtl_expand_sig_idx = 1;
    unit_assert(pqalgo_verify_rrsig(sig_message,
        &pqctest_dup_full_a_buffer[0], PQCTEST_DUP_CONDENSED_A_LEN,
        &pqctest_dup_pubkey_buffer[0], pqctest_dup_pubkey_buffer_len,
        alg->number, env) == sec_status_secure);
    test_check_expanded_tail(&rrset, PQCTEST_DUP_CONDENSED_A_LEN,
        tail_a, tail_a_len);

    test_make_condensed_rrset(region, &rrset,
        &pqctest_dup_full_b_buffer[0], PQCTEST_DUP_CONDENSED_B_LEN);
    env->mtl_expand_rrset = &rrset;
    unit_assert(pqalgo_verify_rrsig(sig_message,
        &pqctest_dup_full_b_buffer[0], PQCTEST_DUP_CONDENSED_B_LEN,
        &pqctest_dup_pubkey_buffer[0], pqctest_dup_pubkey_buffer_len,
        alg->number, env) == sec_status_secure);
    test_check_expanded_tail(&rrset, PQCTEST_DUP_CONDENSED_B_LEN,
        tail_b, tail_b_len);

    /* Retain both independently authenticated ladders query-locally, evict
     * the global ladder cache, and repeat exact tail expansion. */
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_dup_full_b_buffer[0],
        pqctest_dup_full_b_buffer_len, &pqctest_dup_pubkey_buffer[0],
        pqctest_dup_pubkey_buffer_len, alg->number, env, &signer_name) ==
        LDNS_STATUS_OK);
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_dup_full_a_buffer[0],
        pqctest_dup_full_a_buffer_len, &pqctest_dup_pubkey_buffer[0],
        pqctest_dup_pubkey_buffer_len, alg->number, env, &signer_name) ==
        LDNS_STATUS_OK);
    unit_assert(list.head != NULL && list.head->next != NULL);
    ladder_cache_clear(env->ladder_cache);

    test_make_condensed_rrset(region, &rrset,
        &pqctest_dup_full_a_buffer[0], PQCTEST_DUP_CONDENSED_A_LEN);
    env->mtl_expand_rrset = &rrset;
    unit_assert(pqalgo_verify_rrsig(sig_message,
        &pqctest_dup_full_a_buffer[0], PQCTEST_DUP_CONDENSED_A_LEN,
        &pqctest_dup_pubkey_buffer[0], pqctest_dup_pubkey_buffer_len,
        alg->number, env) == sec_status_secure);
    test_check_expanded_tail(&rrset, PQCTEST_DUP_CONDENSED_A_LEN,
        tail_a, tail_a_len);

    test_make_condensed_rrset(region, &rrset,
        &pqctest_dup_full_b_buffer[0], PQCTEST_DUP_CONDENSED_B_LEN);
    env->mtl_expand_rrset = &rrset;
    unit_assert(pqalgo_verify_rrsig(sig_message,
        &pqctest_dup_full_b_buffer[0], PQCTEST_DUP_CONDENSED_B_LEN,
        &pqctest_dup_pubkey_buffer[0], pqctest_dup_pubkey_buffer_len,
        alg->number, env) == sec_status_secure);
    test_check_expanded_tail(&rrset, PQCTEST_DUP_CONDENSED_B_LEN,
        tail_b, tail_b_len);

    env->mtl_expand_rrset = NULL;
    env->mtl_ladders = NULL;
    env->mtl_ladder_region = NULL;
    sldns_buffer_free(sig_message);
    regional_destroy(region);
    test_setup_test_env_free(env);
}

/**
 * A validated condensed RRSIG is expanded with the exact authenticated signed
 * ladder in the query-region RRset copy, independently of the global cache.
 */
static void
test_pqalgo_expands_condensed_rrsig(void)
{
    struct module_env* env = test_setup_test_env();
    struct regional* region = regional_create();
    struct mtl_ladder_list list;
    struct domain_name signer_name;
    struct ub_packed_rrset_key rrset;
    struct packed_rrset_data* d;
    struct packed_rrset_data* nd;
    struct val_qstate vq;
    char labels[] = {7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    sldns_buffer* sig_message;
    PQC_DNSSEC_ALGOS* alg = val_algo_props("MTL-ML-DSA-44");
    size_t total = 2, len0 = 6, len1 = 2 + pqctest_condensed_sig_buffer_len;
    size_t dsize, signed_len = pqctest_full_sig_buffer_len -
        pqctest_condensed_sig_buffer_len;
    uint8_t* p;
    uint16_t rdlen;

    unit_assert(region != NULL);
    unit_assert(alg != NULL);
    memset(&list, 0, sizeof(list));
    memset(&vq, 0, sizeof(vq));
    memset(&rrset, 0, sizeof(rrset));
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);
    sig_message = sldns_buffer_new(pqctest_message_buffer_len);
    sldns_buffer_write(sig_message, &pqctest_message_buffer[0],
        pqctest_message_buffer_len);

    env->mtl_ladders = &list;
    env->mtl_ladder_region = region;
    env->mtl_vq = &vq;
    unit_assert(pqalgo_verify_rrsig_mtl_ladder(&pqctest_full_sig_buffer[0],
        pqctest_full_sig_buffer_len, &pqctest_pubkey_buffer[0],
        pqctest_pubkey_buffer_len, alg->number, env, &signer_name) ==
        LDNS_STATUS_OK);
    unit_assert(list.head != NULL);
    ladder_cache_clear(env->ladder_cache);
    {
        MTLLIB_BUFFER* bad_ladder = NULL;
        unsigned char key_hash[32];
        test_pq_key_hash(&pqctest_pubkey_buffer[0],
            pqctest_pubkey_buffer_len, key_hash);
        unit_assert(mtllib_buffer_initialize(&bad_ladder, signed_len,
            &pqctest_full_sig_buffer[pqctest_condensed_sig_buffer_len]) ==
            MTLLIB_OK);
        bad_ladder->buffer_position = signed_len;
        bad_ladder->buffer_data[signed_len - 1] ^= 0x01;
        /* Add an unrelated authenticated-tail candidate at the list head;
         * the valid exact ladder must still be selected. */
        unit_assert(ladder_local_add(&list, region, bad_ladder, 16,
            &signer_name, key_hash) == 1);
        mtllib_buffer_free(bad_ladder);
    }

    dsize = sizeof(struct packed_rrset_data) +
        total * sizeof(size_t) + total * sizeof(uint8_t*) +
        total * sizeof(time_t) + len0 + len1;
    d = (struct packed_rrset_data*)regional_alloc(region, dsize);
    unit_assert(d != NULL);
    memset(d, 0, dsize);
    d->count = 1;
    d->rrsig_count = 1;
    d->rr_len = (size_t*)((uint8_t*)d + sizeof(*d));
    d->rr_data = (uint8_t**)&d->rr_len[total];
    d->rr_ttl = (time_t*)&d->rr_data[total];
    p = (uint8_t*)&d->rr_ttl[total];
    d->rr_len[0] = len0;
    d->rr_data[0] = p;
    p += len0;
    d->rr_len[1] = len1;
    d->rr_data[1] = p;
    d->rr_data[1][0] = (uint8_t)((len1 - 2) >> 8);
    d->rr_data[1][1] = (uint8_t)((len1 - 2) & 0xff);
    memcpy(d->rr_data[1] + 2, &pqctest_condensed_sig_buffer[0],
        pqctest_condensed_sig_buffer_len);
    rrset.entry.data = d;
    env->mtl_expand_rrset = &rrset;
    env->mtl_expand_sig_idx = 1;

    unit_assert(pqalgo_verify_rrsig(sig_message,
        &pqctest_condensed_sig_buffer[0],
        pqctest_condensed_sig_buffer_len,
        &pqctest_pubkey_buffer[0], pqctest_pubkey_buffer_len,
        alg->number, env) == sec_status_secure);
    nd = (struct packed_rrset_data*)rrset.entry.data;
    unit_assert(nd != d);
    unit_assert(nd->rr_len[1] == len1 + signed_len);
    rdlen = (uint16_t)(nd->rr_len[1] - 2);
    unit_assert(nd->rr_data[1][0] == (uint8_t)(rdlen >> 8));
    unit_assert(nd->rr_data[1][1] == (uint8_t)(rdlen & 0xff));
    unit_assert(memcmp(nd->rr_data[1] + len1,
        &pqctest_full_sig_buffer[pqctest_condensed_sig_buffer_len],
        signed_len) == 0);

    /* One authentication charge per expensive operation. */
    env->cfg->val_validation_attempts = 1;
    vq.num_validation_attempts = 0;
    unit_assert(pqalgo_mtl_charge_attempt(env) == 1);
    unit_assert(pqalgo_mtl_charge_attempt(env) == 1);
    unit_assert(pqalgo_mtl_charge_attempt(env) == 0);

    env->mtl_expand_rrset = NULL;
    env->mtl_vq = NULL;
    env->mtl_ladders = NULL;
    env->mtl_ladder_region = NULL;
    sldns_buffer_free(sig_message);
    regional_destroy(region);
    test_setup_test_env_free(env);
}

#endif /* PQC_ALGO_MTL_ENABLED */

/** test post-quantum MTL code */
void pqalgo_test(void)
{
    unit_show_feature("post-quantum DNSSEC");
#ifdef PQC_ALGO_MTL_ENABLED
    test_bytes_to_uint32();
#endif
    test_pqalgo_is_post_quantum_algorithm();
    test_pqalgo_is_mtl_mode_algorithm();
    test_pqalgo_verify_mtl_full_signature();
#ifdef PQC_ALGO_MTL_ENABLED
    test_pqalgo_verify_rrsig_mtl_raw();
    test_pqalgo_verify_rrsig_mtl_ladder();
    test_pqalgo_verify_rrsig();
    test_pqalgo_local_ladder_cache();
    test_pqalgo_expands_condensed_rrsig();
    test_pqalgo_ambiguous_authenticated_ladders();
#endif
}