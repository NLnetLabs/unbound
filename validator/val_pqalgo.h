/*
 * validator/val_pqalgo.h - validator post-quantum security algorithm functions.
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
 * The functions help with NSEC checking, the different NSEC proofs
 * for denial of existence, and proofs for presence of types.
 */

#ifndef VALIDATOR_VAL_PQALGO_H
#define VALIDATOR_VAL_PQALGO_H
#include "config.h"
#ifdef PQC_ALGO_MTL_ENABLED
#include <mtllib/mtl.h>
#endif
#include <openssl/obj_mac.h>

/* packed_rrset on top to define enum types (forced by c99 standard) */
#include "util/data/packed_rrset.h"
#include "util/module.h"
#include "sldns/sbuffer.h"
#include "services/cache/ladder.h"

/* Macros and value definitions */
#define BIG_ENDIAN_PLATFORM (!*(uint8_t *)&(uint16_t){1})
#define OID_LEN 6
#define LADDER_MAX_CACHE 128

#define LDNS_STATUS_OK 0
#define LDNS_STATUS_MEM_ERR 8
#define LDNS_STATUS_CRYPTO_BOGUS 35
#define LDNS_STATUS_CRYPTO_EXTEND 99

/* Function Prototypes */
uint8_t pqalgo_is_post_quantum_algorithm(int algo);
uint8_t pqalgo_is_mtl_mode_algorithm(int algo);
uint16_t pqalgo_get_mtl_sec_param(int algo);
size_t  pqalgo_get_pqc_key_size(int algo);
uint8_t pqalgo_is_openssl_algorithm(int algo);
const char* pqalgo_get_openssl_name(int algo);

uint8_t pqalgo_verify_rrsig(sldns_buffer *buf, unsigned char *sig, size_t siglen,
                            unsigned char *key, size_t keylen, uint8_t algo,
                            struct module_env* env);

uint8_t pqalgo_verify_rrsig_mtl_raw(unsigned char *sig, size_t siglen,
                                    sldns_buffer *rrset, unsigned char *key,
                                    size_t keylen, uint8_t algo, struct module_env* env);
uint8_t pqalgo_verify_rrsig_mtl_ladder(unsigned char *sig, size_t siglen,
                               unsigned char *key, size_t keylen,
                               uint8_t algo, struct module_env* env,
                               struct domain_name *signer_name);

/* Internal Functions that may be useful elsewhere */
uint8_t pqalgo_verify_mtl_full_signature(unsigned char *sig, size_t siglen, uint8_t algo_id);
struct domain_name * pqalgo_get_rrsig_signers_name(sldns_buffer *rrset);

struct reply_info;
struct key_entry_key;
struct regional;
/**
 * Pre-authenticate full MTL signed ladders in a response message before RRset
 * validation, adding query-local copies for order-independent condensed use.
 */
struct val_qstate;
void pqalgo_mtl_preverify_message(struct module_env* env,
	struct reply_info* rep, struct key_entry_key* key_entry,
	struct regional* region, struct val_qstate* vq);

/** Charge one underlying MTL cryptographic verification attempt. */
int pqalgo_mtl_charge_attempt(struct module_env* env);

#endif /* VALIDATOR_VAL_PQALGO_H */