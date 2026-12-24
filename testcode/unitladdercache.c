/*
 * testcode/unitladdercache.c - MTL ladder caching test.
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
 * This file contains unit test for MTL ladder caching
 */
#include "config.h"
#ifdef PQC_ALGO_MTL_ENABLED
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

#include "util/data/packed_rrset.h"
#include "validator/val_pqalgo.h"
#include "validator/val_secalgo.h"

#include <mtllib/mtl.h>
#include <time.h>

#include "util/storage/lookup3.h"
#include "util/storage/lruhash.h"
#include "util/storage/slabhash.h"
#include "util/data/packed_rrset.h"
#include <pthread.h>

#define TEST_MAX_QUERY_NUM 20
#define TEST_SID_LENGTH 8
static const uint8_t test_key_hash[LADDER_CACHE_KEY_HASH_LEN] = {0};
static const uint8_t test_key_hash2[LADDER_CACHE_KEY_HASH_LEN] = {1};

uint32_t node_count;
struct config_file *ladder_cache_cfg;

/**
 * Static helper functions for the tests below
 */

static void
test_ladder_cache_count_record(struct lruhash_entry *e, void *ATTR_UNUSED(userdata))
{
    if (e != NULL)
    {
        node_count++;
    }
}

static uint32_t
test_ladder_cache_count_nodes(struct ladder_cache *l)
{
    node_count = 0;
    slabhash_traverse(&l->table, 0, test_ladder_cache_count_record, NULL);
    return node_count;
}

static MTLLIB_BUFFER *
test_ladder_cache_setup_ladder(uint8_t rung_count)
{
    LADDER *test_ladder;
    MTLLIB_BUFFER *mtl_ladder;
    uint8_t sid[] = {0xac,0x03,0x66,0x96,0x74,0x4b,0x7e,0x49,0x53,0xdb,0xe3,0xfc,0xcc,0x9f,0x41,0x1b,
                     0x33,0x3b,0x5c,0xb3,0xda,0x8e,0x26,0x51,0xda,0xc6,0x72,0x3d,0xb7,0xfc,0x8e,0xe9};
    size_t hash_size = 16;
    // Rung (0,3)
    uint8_t rung1_hash[] = {0xe4,0xb5,0x72,0xc1,0x7c,0xee,0x1c,0x78,0x16,0x07,0x3b,0xfe,0x06,0xc0,0x6b,0x9b};
    // Rung (4,5)
    uint8_t rung2_hash[] = {0x70,0x29,0x8f,0x74,0xbe,0xac,0x51,0x98,0xa2,0xbe,0x23,0x3d,0x5d,0xf6,0x63,0xd5};
    uint8_t* buffer_ptr = NULL;
    size_t buffer_ptr_len = 0;

    if (rung_count > 2)
    {
        return NULL;
    }

    // Setup a test ladder to verify the signature with
    test_ladder = calloc(1, sizeof(LADDER));
    if (test_ladder != NULL)
    {
        test_ladder->flags = 0;
        test_ladder->rung_count = rung_count;
        test_ladder->sid.length = hash_size * 2;
        memcpy(test_ladder->sid.id, sid, hash_size * 2);
        test_ladder->rungs = calloc(rung_count, sizeof(RUNG));
        if (rung_count >= 1)
        {
            test_ladder->rungs[0].left_index = 0;
            test_ladder->rungs[0].right_index = 3;
            test_ladder->rungs[0].hash_length = hash_size;
            memcpy(test_ladder->rungs[0].hash, &rung1_hash[0], hash_size);
        }
        if (rung_count >= 2)
        {
            test_ladder->rungs[1].left_index = 4;
            test_ladder->rungs[1].right_index = 5;
            test_ladder->rungs[1].hash_length = hash_size;
            memcpy(test_ladder->rungs[1].hash, &rung2_hash[0], hash_size);
        }
    }

    buffer_ptr_len = mtl_ladder_to_buffer(test_ladder, hash_size, &buffer_ptr);
    // Allocate an internal buffer (with 3rd parameter NULL) so buffer free does the cleanup
    if(mtllib_buffer_initialize(&mtl_ladder, buffer_ptr_len, NULL) != MTLLIB_OK) {
        fprintf(stderr, "  ERROR - Unable to allocate buffer\n");
        return NULL;
    }
    memset(mtl_ladder->buffer_data, 0, buffer_ptr_len);
    memcpy(mtl_ladder->buffer_data, buffer_ptr, buffer_ptr_len);
    mtl_ladder->buffer_position = buffer_ptr_len;
    free(buffer_ptr);

    return mtl_ladder;
}

/**
 * Test the ladder cache creates
 */
static void
test_ladder_cache_create_delete(void)
{
    struct ladder_cache *lc = NULL;

    // Test creating a new ladder cache
    lc = ladder_cache_create(ladder_cache_cfg);
    unit_assert(lc != NULL);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    ladder_cache_delete(lc);

    // test passing in bad parameters
    unit_assert(ladder_cache_create(NULL) == NULL);

    // Make sure delete of NULL does not crach
    ladder_cache_delete(NULL);
}

/**
 * Test the cache adjust/initialize function
 */
static void
test_ladder_cache_adjust(void)
{
    struct config_file *cfg = config_create();
    struct ladder_cache *lc = NULL;
    struct ladder_cache *tmp_lc = NULL;

    // Test creating a new ladder cache
    lc = ladder_cache_adjust(lc, cfg);
    unit_assert(lc != NULL);
    unit_assert(lc->table.size == 4);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    // Test updates to the ladder which require no changes
    tmp_lc = ladder_cache_adjust(lc, cfg);
    unit_assert(lc == tmp_lc);
    unit_assert(tmp_lc->table.size == 4);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);
    unit_assert(test_ladder_cache_count_nodes(tmp_lc) == 0);

    // Test updates to the ladder which require changes
    cfg->ladder_cache_slabs = 2;
    tmp_lc = ladder_cache_adjust(lc, cfg);

    unit_assert(tmp_lc->table.size == 2);
    unit_assert(test_ladder_cache_count_nodes(tmp_lc) == 0);
    cfg->ladder_cache_slabs = 4;

    // Test null parameters - First param NULL is tested above
    unit_assert(ladder_cache_adjust(tmp_lc, NULL) == NULL);

    ladder_cache_delete(tmp_lc);
    config_delete(cfg);
}

/**
 * Test the cache update and replace function
 */
static void
test_ladder_cache_update(void)
{
    struct ladder_cache *lc = NULL;
    MTLLIB_BUFFER *test_ladder1 = test_ladder_cache_setup_ladder(1);
    MTLLIB_BUFFER *test_ladder2 = test_ladder_cache_setup_ladder(2);
    MTLLIB_BUFFER *test_ladder3 = test_ladder_cache_setup_ladder(2);
    test_ladder3->buffer_data[6] = 0x44;
    size_t hash_size = 16;
    struct domain_name signer_name;
    char labels[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);

    // Initalize the cache
    lc = ladder_cache_adjust(lc, ladder_cache_cfg);
    unit_assert(lc != NULL);
    unit_assert(lc->table.size == 4);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    // Test adding a ladder to the cache
    unit_assert(ladder_cache_update(lc, test_ladder1, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 1);

    // Test adding a ladder to the cache a second time - no change
    unit_assert(ladder_cache_update(lc, test_ladder1, hash_size, &signer_name, test_key_hash) == 2);
    unit_assert(test_ladder_cache_count_nodes(lc) == 1);
    mtllib_buffer_free(test_ladder1);

    // Retain a second authenticated ladder for the same SID/signer/key.
    unit_assert(ladder_cache_update(lc, test_ladder2, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 2);
    // Exact tail reuse is detected independently of the first retained ladder.
    unit_assert(ladder_cache_update(lc, test_ladder2, hash_size, &signer_name, test_key_hash) == 2);
    unit_assert(test_ladder_cache_count_nodes(lc) == 2);

    // A different SID creates another entry.
    unit_assert(ladder_cache_update(lc, test_ladder3, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 3);

    // The same ladder authenticated by a different public key is a separate entry.
    unit_assert(ladder_cache_update(lc, test_ladder2, hash_size, &signer_name, test_key_hash2) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 4);

    // Test with NULL parameters
    unit_assert(ladder_cache_update(NULL, test_ladder3, hash_size, &signer_name, test_key_hash) == 0);
    unit_assert(test_ladder_cache_count_nodes(lc) == 4);
    unit_assert(ladder_cache_update(lc, NULL, hash_size, &signer_name, test_key_hash) == 0);
    unit_assert(test_ladder_cache_count_nodes(lc) == 4);
    unit_assert(ladder_cache_update(lc, test_ladder3, 0, &signer_name, test_key_hash) == 0);
    unit_assert(test_ladder_cache_count_nodes(lc) == 4);
    unit_assert(ladder_cache_update(lc, test_ladder3, hash_size, NULL, test_key_hash) == 0);
    unit_assert(test_ladder_cache_count_nodes(lc) == 4);
    unit_assert(ladder_cache_update(lc, test_ladder3, hash_size, &signer_name, NULL) == 0);
    unit_assert(test_ladder_cache_count_nodes(lc) == 4);

    mtllib_buffer_free(test_ladder2);
    mtllib_buffer_free(test_ladder3);
    ladder_cache_delete(lc);
}

/**
 * Test the function that determines if a ladder is in cache
 */
static void
test_ladder_cache_ladder_exists(void)
{
    struct ladder_cache *lc = NULL;
    MTLLIB_BUFFER *test_ladder1 = test_ladder_cache_setup_ladder(1);
    MTLLIB_BUFFER *test_ladder2 = test_ladder_cache_setup_ladder(2);
    MTLLIB_BUFFER *test_ladder3 = test_ladder_cache_setup_ladder(2);
    test_ladder3->buffer_data[6] = 0x44;
    size_t hash_size = 16;
    struct domain_name signer_name;
    char labels[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);
    struct domain_name signer_name2;
    char labels2[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'n', 'e', 't', 0};
    signer_name2.length = sizeof(labels2);
    memcpy(signer_name2.labels, labels2, signer_name2.length);

    // Initalize the cache
    lc = ladder_cache_adjust(lc, ladder_cache_cfg);
    unit_assert(lc != NULL);
    unit_assert(lc->table.size == 4);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    // Add a test ladder to the cache
    unit_assert(ladder_cache_update(lc, test_ladder1, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 1);

    // Test with one ladder in cache
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder2, hash_size, &signer_name, test_key_hash) == 0);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder3, hash_size, &signer_name, test_key_hash) == 0);

    // A second ladder with the same SID and signer is retained by tail hash.
    unit_assert(ladder_cache_update(lc, test_ladder2, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 2);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder2, hash_size, &signer_name, test_key_hash) == 1);

    // A third ladder with a different SID creates another entry.
    unit_assert(ladder_cache_update(lc, test_ladder3, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 3);

    // Test with three ladders in cache
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder2, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder3, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, hash_size, &signer_name, test_key_hash2) == 0);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder3, hash_size, &signer_name, test_key_hash2) == 0);
    
    // Test signer binding
    unit_assert(ladder_cache_update(lc, test_ladder2, hash_size, &signer_name2, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 4);

    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder2, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder3, hash_size, &signer_name, test_key_hash) == 1);

    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, hash_size, &signer_name2, test_key_hash) == 0);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder2, hash_size, &signer_name2, test_key_hash) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder3, hash_size, &signer_name2, test_key_hash) == 0);


    // Test with null parameters
    unit_assert(ladder_cache_ladder_exists(NULL, test_ladder1, hash_size, &signer_name, test_key_hash) == 0);
    unit_assert(ladder_cache_ladder_exists(lc, NULL, hash_size, &signer_name, test_key_hash) == 0);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, 0, &signer_name, test_key_hash) == 0);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, hash_size, NULL, test_key_hash) == 0);
    unit_assert(ladder_cache_ladder_exists(lc, test_ladder1, hash_size, &signer_name, NULL) == 0);

    mtllib_buffer_free(test_ladder1);
    mtllib_buffer_free(test_ladder2);
    mtllib_buffer_free(test_ladder3);
    ladder_cache_delete(lc);
}


/**
 * Test the cache find rung function
 */
static void
test_ladder_cache_find_ladder(void)
{
    struct ladder_cache *lc = NULL;
    MTLLIB_BUFFER *test_ladder = test_ladder_cache_setup_ladder(2);
    SERIESID sid;
    size_t hash_size = 16;
    struct domain_name signer_name;
    char labels[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);

    // Initalize the cache
    lc = ladder_cache_adjust(lc, ladder_cache_cfg);
    unit_assert(lc != NULL);
    unit_assert(lc->table.size == 4);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    // Add a test ladder to the cache
    unit_assert(ladder_cache_update(lc, test_ladder, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 1);

    ladder_buffer_get_sid(test_ladder, hash_size, &sid);

    // Test for existing ID (find returns a caller-owned copy)
    MTLLIB_BUFFER *found = ladder_cache_find_ladder(lc, &sid, hash_size, &signer_name, test_key_hash);
    unit_assert(found != NULL);
    unit_assert(ladder_cache_is_ladder_equal(found, test_ladder) == 1);
    mtllib_buffer_free(found);

    // Test for non-existing ID
    sid.id[4] = 0x44;
    unit_assert(ladder_cache_find_ladder(lc, &sid, hash_size, &signer_name, test_key_hash) == NULL);
    
    mtllib_buffer_free(test_ladder);
}

/**
 * Test the ladder cache flush function
 */
static void
test_ladder_cache_clear(void)
{
    struct ladder_cache *lc = NULL;
    MTLLIB_BUFFER *test_ladder1 = test_ladder_cache_setup_ladder(1);
    MTLLIB_BUFFER *test_ladder2 = test_ladder_cache_setup_ladder(2);
    MTLLIB_BUFFER *test_ladder3 = test_ladder_cache_setup_ladder(2);
    test_ladder3->buffer_data[6] = 0x44;
    size_t hash_size = 16;
    struct domain_name signer_name;
    char labels[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);

    // Initalize the cache
    lc = ladder_cache_adjust(lc, ladder_cache_cfg);
    unit_assert(lc != NULL);
    unit_assert(lc->table.size == 4);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    // Add a test ladder to the cache
    unit_assert(ladder_cache_update(lc, test_ladder1, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 1);

    // Add a second ladder to the cache
    unit_assert(ladder_cache_update(lc, test_ladder3, hash_size, &signer_name, test_key_hash) == 1);
    unit_assert(test_ladder_cache_count_nodes(lc) == 2);

    // Test clearing the cache
    ladder_cache_clear(lc);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    // Test clearing the cache with NULL parameter
    ladder_cache_clear(NULL);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    mtllib_buffer_free(test_ladder1);
    mtllib_buffer_free(test_ladder2);
    mtllib_buffer_free(test_ladder3);
    ladder_cache_delete(lc);
}

/**
 * Update the LRU access for a given ladder reference
 */
static void
test_ladder_cache_touch(void)
{
    struct ladder_cache *lc = NULL;
    MTLLIB_BUFFER *test_ladder = test_ladder_cache_setup_ladder(2);

    struct domain_name signer_name;
    char labels[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);

    hashvalue_type h = 0;
    uint16_t i;
    // uint16_t s;
    uint8_t sids[12][TEST_SID_LENGTH] =
        {{0x01, 0x7b, 0x9f, 0x9b, 0xb6, 0x9d, 0x69, 0x63},
         {0x02, 0x48, 0x61, 0xea, 0x84, 0xe1, 0xe3, 0xb6},
         {0x03, 0x31, 0xe2, 0x3d, 0x0f, 0x93, 0xd7, 0x91},
         {0x04, 0x2e, 0x28, 0xd2, 0xe2, 0xfa, 0xd9, 0xfd},
         {0x05, 0x78, 0x98, 0x2b, 0x15, 0x02, 0x8f, 0x3b},
         {0x06, 0xf0, 0x25, 0xce, 0xd2, 0x08, 0x84, 0xa0},
         {0x07, 0x69, 0x9d, 0xb6, 0x9b, 0x9f, 0x7b, 0x1b},
         {0x08, 0xe3, 0xe1, 0x84, 0xea, 0x61, 0x48, 0x26},
         {0x09, 0xd7, 0x93, 0x0f, 0x3d, 0xe2, 0x31, 0xce},
         {0x0a, 0xd9, 0xfa, 0xe2, 0xd2, 0x28, 0x2e, 0xb6},
         {0x0b, 0x8f, 0x02, 0x15, 0x2b, 0x98, 0x78, 0x75},
         {0x0c, 0x84, 0x08, 0xd2, 0xce, 0x25, 0xf0, 0x4a}};
    size_t hash_size = TEST_SID_LENGTH / 2;  
    SERIESID sid;

    // Initalize the cache
    lc = ladder_cache_adjust(lc, ladder_cache_cfg);
    unit_assert(lc != NULL);
    unit_assert(lc->table.size == 4);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    for(i=0; i<12; i++) {
        memcpy(&test_ladder->buffer_data[6],&sids[i], TEST_SID_LENGTH);
        unit_assert(ladder_cache_update(lc, test_ladder, hash_size, &signer_name, test_key_hash) == 1);
    }

    // Check the LRU Table
    ladder_buffer_get_sid(test_ladder, hash_size, &sid);
    h = hashlittle(&signer_name.labels, signer_name.length, 0xaa);
    struct lruhash *table = slabhash_gettable(&lc->table, h);

    struct lruhash_entry *last = table->lru_end;
    struct lruhash_entry *first = table->lru_start;

    // Verify the current LRU state
    unit_assert(table->lru_start != table->lru_end);
    unit_assert(table->lru_start != last);
    unit_assert(table->lru_end == last);

    // Touch the ladder
    ladder_cache_touch(lc, last->data, last, hash_size);

    // Verify the current LRU state
    unit_assert(table->lru_start != table->lru_end);
    unit_assert(table->lru_start == last);
    unit_assert(table->lru_end != last);
    unit_assert(table->lru_start != first);

    mtllib_buffer_free(test_ladder);
    ladder_cache_delete(lc);
}

/**
 * Test the cache record size calculations
 */
static void
test_ladder_cache_sizefunc(void)
{
    MTLLIB_BUFFER *test_ladder1 = test_ladder_cache_setup_ladder(1);
    MTLLIB_BUFFER *test_ladder2 = test_ladder_cache_setup_ladder(2);
    struct ladder_cache_key test_key;
    memset(&test_key, 0, sizeof(test_key));
    lock_rw_init(&test_key.entry.lock);
    const size_t test_ladder1_size = sizeof(struct ladder_cache_key) +
        sizeof(MTLLIB_BUFFER) + test_ladder1->buffer_position +
        lock_get_mem(&test_key.entry.lock);
    const size_t test_ladder2_size = sizeof(struct ladder_cache_key) +
        sizeof(MTLLIB_BUFFER) + test_ladder2->buffer_position +
        lock_get_mem(&test_key.entry.lock);
    size_t hash_size = 16;
    SERIESID sid;

    ladder_buffer_get_sid(test_ladder1, hash_size, &sid);

    // Test a single rung ladder
    unit_assert(ladder_cache_sizefunc(&test_key, test_ladder1) == test_ladder1_size);

    // Test a double rung ladder
    unit_assert(ladder_cache_sizefunc(&test_key, test_ladder2) == test_ladder2_size);

    // Test NULL parameters
    unit_assert(ladder_cache_sizefunc(NULL, test_ladder1) == 0);
    unit_assert(ladder_cache_sizefunc(&sid, NULL) == 0);

    lock_rw_destroy(&test_key.entry.lock);
    mtllib_buffer_free(test_ladder1);
    mtllib_buffer_free(test_ladder2);
}

/**
 * Test the cache element comparison function
 */
static void
test_ladder_cache_compare(void)
{
    struct ladder_cache_key test1;
    struct ladder_cache_key test2;
    uint8_t sid1[] = {0x36, 0xbd, 0xb6, 0xb3, 0xb4, 0x25, 0xed, 0x90};
    uint8_t sid2[] = {0x36, 0xbd, 0xb8, 0xb3, 0xb4, 0x25, 0xed, 0xaa, 0x29, 0x11};
    char labels1[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    char labels2[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'n', 'e', 't', 0};

    memset(&test1, 0, sizeof(test1));
    memset(&test2, 0, sizeof(test2));
    test1.sid.length = 8;
    memcpy(&test1.sid.id, &sid1[0], test1.sid.length);

    test2.sid.length = 8;
    memcpy(&test2.sid.id, &sid1[0], test2.sid.length);

    test1.signer_name.length = sizeof(labels1);
    memcpy(test1.signer_name.labels, labels1, test1.signer_name.length);
    
    test2.signer_name.length = sizeof(labels1);
    memcpy(test2.signer_name.labels, labels1, test2.signer_name.length);

    // Test the same thing
    unit_assert(ladder_cache_compare(&test1, &test2) == 0);

    // Test different lengths
    test2.sid.length = 10;
    memcpy(&test2.sid.id, &sid2[0], test2.sid.length);
    unit_assert(ladder_cache_compare(&test1, &test2) == -1);
    unit_assert(ladder_cache_compare(&test2, &test1) == 1);

    // Test different SIDS
    test2.sid.length = 8;
    memcpy(&test2.sid.id, &sid2[0], test2.sid.length);
    unit_assert(ladder_cache_compare(&test1, &test2) == -1);
    unit_assert(ladder_cache_compare(&test2, &test1) == 1);

    // Test different length signers
    test2.signer_name.length--;
    unit_assert(ladder_cache_compare(&test1, &test2) == -1);
    unit_assert(ladder_cache_compare(&test2, &test1) == 1);
    test2.signer_name.length++;

    // Test different signers
    test2.signer_name.length = sizeof(labels2);
    memcpy(test2.signer_name.labels, labels2, test2.signer_name.length);
    unit_assert(ladder_cache_compare(&test1, &test2) == -1);
    unit_assert(ladder_cache_compare(&test2, &test1) == 1);

    // Test public-key binding
    test2.signer_name.length = sizeof(labels1);
    memcpy(test2.signer_name.labels, labels1, test2.signer_name.length);
    memcpy(test2.sid.id, &sid1[0], test2.sid.length);
    test2.key_hash[0] = 0x42;
    unit_assert(ladder_cache_compare(&test1, &test2) != 0);
    unit_assert(ladder_cache_compare(&test2, &test1) != 0);
    test2.key_hash[0] = 0;

    // Test exact tail hash binding
    test2.tail_hash[0] = 0x24;
    unit_assert(ladder_cache_compare(&test1, &test2) != 0);
    unit_assert(ladder_cache_compare(&test2, &test1) != 0);
    test2.tail_hash[0] = 0;
    unit_assert(ladder_cache_compare(&test1, &test2) == 0);

    // Test NULL values
    unit_assert(ladder_cache_compare(NULL, &test2) == -1);
    unit_assert(ladder_cache_compare(&test1, NULL) == 1);
}

/**
 * Test the ladder cache key free function
 */
static void
test_ladder_cache_key_free(void)
{
    MTLLIB_BUFFER *data_ptr = calloc(1, sizeof(struct ladder_cache_key));

    unit_assert(data_ptr != NULL);
    ladder_cache_key_free(data_ptr, NULL);
    ladder_cache_key_free(NULL, NULL);

    // Since ladder_cache_data_free doesn't return anything
    // and only passes pointer which cannot be updated
    // this test is just checking for segmentation faults
    unit_assert(1 == 1);
}

/**
 * Test the ladder cache data free function
 */
static void
test_ladder_cache_data_free(void)
{
    MTLLIB_BUFFER *data_ptr = test_ladder_cache_setup_ladder(1);

    unit_assert(data_ptr != NULL);
    ladder_cache_data_free(data_ptr, NULL);
    ladder_cache_data_free(NULL, NULL);

    // Since ladder_cache_data_free doesn't return anything
    // and only passes pointer which cannot be updated
    // this test is just checking for segmentation faults
    unit_assert(1 == 1);
}

/**
 * Test the ladder comparison function
 */
static void
test_ladder_cache_is_ladder_equal(void)
{
    MTLLIB_BUFFER *test_ladder1 = test_ladder_cache_setup_ladder(1);
    MTLLIB_BUFFER *test_ladder2 = test_ladder_cache_setup_ladder(2);
    MTLLIB_BUFFER *test_ladder3 = test_ladder_cache_setup_ladder(2);
    size_t hash_size = 16;

    // Test similar ladders
    unit_assert(ladder_cache_is_ladder_equal(test_ladder3, test_ladder2) == 1);

    // Test ladders with different rungs
    unit_assert(ladder_cache_is_ladder_equal(test_ladder1, test_ladder2) == 0);

    // Test with different SID
    test_ladder3->buffer_data[6] = 0x44;
    unit_assert(ladder_cache_is_ladder_equal(test_ladder3, test_ladder2) == 0);

    // Test NULL parameters
    unit_assert(ladder_cache_is_ladder_equal(NULL, test_ladder2) == 0);
    unit_assert(ladder_cache_is_ladder_equal(test_ladder3, NULL) == 0);

    mtllib_buffer_free(test_ladder1);
    mtllib_buffer_free(test_ladder2);
    mtllib_buffer_free(test_ladder3);        
}

/**
 * Test the ladder operation full cycle
 */
static void
test_ladder_cache_full_operation(void)
{
    struct config_file *cfg = config_create();
    struct ladder_cache *lc = NULL;
    MTLLIB_BUFFER *test_ladder = test_ladder_cache_setup_ladder(2);
    hashvalue_type h = 0;
    uint16_t i;
    uint16_t s;
    uint16_t max_node_count = 5;
    uint8_t sids[TEST_MAX_QUERY_NUM][8] =
        {{0x1b, 0x7b, 0x9f, 0x9b, 0xb6, 0x9d, 0x69, 0x63},
         {0x26, 0x48, 0x61, 0xea, 0x84, 0xe1, 0xe3, 0xb6},
         {0xce, 0x31, 0xe2, 0x3d, 0x0f, 0x93, 0xd7, 0x91},
         {0x75, 0x78, 0x98, 0x2b, 0x15, 0x02, 0x8f, 0x3b},
         {0x4a, 0xf0, 0x25, 0xce, 0xd2, 0x08, 0x84, 0xa0},
         {0x3a, 0x66, 0xdd, 0x49, 0xf9, 0xb4, 0xda, 0xaf},
         {0xe2, 0x02, 0x81, 0xc4, 0xfd, 0x5a, 0xc1, 0x72},
         {0xd2, 0x5a, 0x9e, 0xe8, 0x5c, 0x2d, 0x23, 0xa6},
         {0x1d, 0x49, 0x74, 0xef, 0x51, 0xf8, 0x8f, 0x8b},
         {0x5e, 0x6d, 0xd4, 0x57, 0x21, 0xaf, 0x06, 0x04},
         {0xb1, 0x87, 0xc8, 0xae, 0xe2, 0x8a, 0x21, 0xb4},
         {0xe4, 0xbf, 0x9c, 0x40, 0xec, 0xc0, 0xe6, 0x09},
         {0x09, 0x5a, 0xf9, 0x5a, 0x52, 0x88, 0xe6, 0xb0},
         {0xf5, 0xba, 0x07, 0x17, 0x69, 0x0d, 0x1b, 0x1b},
         {0x94, 0xe3, 0xc9, 0x76, 0x6d, 0xea, 0x2b, 0x51},
         {0xa9, 0xc7, 0x91, 0x95, 0x87, 0x77, 0x9f, 0x90},
         {0xd1, 0x98, 0xeb, 0x23, 0x20, 0xd1, 0xd3, 0x16},
         {0x8b, 0xda, 0x2d, 0xf5, 0xe7, 0x48, 0x10, 0x7c},
         {0x2b, 0xd9, 0xf2, 0x99, 0xc4, 0x1d, 0xea, 0x6d}};
    size_t hash_size = 16;

    struct domain_name signer_names[2] = {     // Labels that hash to different buckets
        { .labels = {1, 'a', 3, 'c', 'o', 'm', 0}, .length = 7},
        { .labels = {1, 'f', 3, 'c', 'o', 'm', 0}, .length = 7},
    };
    uint8_t expected_node_count[TEST_MAX_QUERY_NUM] =
        {1, 2, 3, 3, 4, 4, 5, 5, 5, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6};
    uint8_t bucket_input_list[TEST_MAX_QUERY_NUM] =
        {0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 1, 1, 1, 0, 1};

    cfg->ladder_cache_size = 4096;
    cfg->ladder_cache_slabs = 2;

    // Initalize the cache
    lc = ladder_cache_adjust(lc, cfg);
    unit_assert(lc != NULL);
    unit_assert(lc->table.size == 2);
    unit_assert(test_ladder_cache_count_nodes(lc) == 0);

    for (i = 0; i < TEST_MAX_QUERY_NUM; i++)
    {
        // Give each ladder a unique sid
        memcpy(&test_ladder->buffer_data[2], sids[i], TEST_SID_LENGTH);

        // Add the ladder to the cache
        unit_assert(ladder_cache_update(lc, test_ladder, hash_size, &signer_names[bucket_input_list[i]], test_key_hash) == 1);
#ifdef ENABLE_LOCK_CHECKS
        /* Lock-check bookkeeping increases each entry size and changes the
         * exact LRU eviction point. */
        unit_assert(test_ladder_cache_count_nodes(lc) <= 5);
#else
        unit_assert(test_ladder_cache_count_nodes(lc) == expected_node_count[i]);
#endif
    }

    mtllib_buffer_free(test_ladder);
    ladder_cache_delete(lc);
    config_delete(cfg);
}


/** Test retrieving SigTags */
static void
test_ladder_cache_sigtag(void) {
    uint8_t hash_size = 16;
    MTLLIB_BUFFER *option_data = NULL;
    #define TEST_LADDER_LEN (2 + 32 + 2 + (32 * 2))
    uint8_t sigtag_len = hash_size * 2 + MTL_INDEX_LEN;
    struct domain_name signer_names[4] = {     
        { .labels = {1, 'a', 3, 'c', 'o', 'm', 0}, .length = 7},
        { .labels = {1, 'b', 3, 'c', 'o', 'm', 0}, .length = 7}, // Hashes to same bucket
        { .labels = {1, 'f', 3, 'c', 'o', 'm', 0}, .length = 7}, // Hashes to different bucket
        { .labels = {1, 'g', 3, 'c', 'o', 'm', 0}, .length = 7}, // Uncached domain
    };
    uint8_t ladder[TEST_LADDER_LEN]; // SID and 2 rungs
    MTLLIB_BUFFER *ladder_buff;
    mtllib_buffer_initialize(&ladder_buff, TEST_LADDER_LEN, ladder);

    struct config_file *cfg = config_create();
    cfg->ladder_cache_slabs = 2;
    struct ladder_cache *lc = ladder_cache_create(cfg);


    // Add test ladders 
    memset(ladder, 1, TEST_LADDER_LEN);
    uint16_to_bytes(ladder, 0); // Flags
    uint16_to_bytes(ladder + 2 + 32, 2); // Rung count
    mtl_index_to_bytes(ladder + 2 + 32 + 2, -10); // Not a valid address -- shouldn't effect ability to parse out right_index
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + MTL_INDEX_LEN, 10);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + 32, -11);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + 32 + MTL_INDEX_LEN, 11);
    ladder_cache_update(lc, ladder_buff, hash_size, &signer_names[0], test_key_hash);

    memset(ladder, 2, TEST_LADDER_LEN);
    uint16_to_bytes(ladder, 0); // Flags
    uint16_to_bytes(ladder + 2 + 32, 2); // Rung count
    mtl_index_to_bytes(ladder + 2 + 32 + 2, -20);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + MTL_INDEX_LEN, 20);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + 32, -21);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + 32 + MTL_INDEX_LEN, 21);
    ladder_cache_update(lc, ladder_buff, hash_size, &signer_names[1], test_key_hash);

    memset(ladder, 3, TEST_LADDER_LEN);
    uint16_to_bytes(ladder, 0); // Flags
    uint16_to_bytes(ladder + 2 + 32, 2); // Rung count
    mtl_index_to_bytes(ladder + 2 + 32 + 2, -30);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + MTL_INDEX_LEN, 30);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + 32, -31);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + 32 + MTL_INDEX_LEN, 31);
    ladder_cache_update(lc, ladder_buff, hash_size, &signer_names[2], test_key_hash);

    memset(ladder, 4, TEST_LADDER_LEN);
    uint16_to_bytes(ladder, 0); // Flags
    uint16_to_bytes(ladder + 2 + 32, 2); // Rung count
    mtl_index_to_bytes(ladder + 2 + 32 + 2, -41);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + MTL_INDEX_LEN, 41);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + 32, -40);
    mtl_index_to_bytes(ladder + 2 + 32 + 2 + 32 + MTL_INDEX_LEN, 40); // rungs out of order should still find the correct maximum right_index
    ladder_cache_update(lc, ladder_buff, hash_size, &signer_names[0], test_key_hash);

    uint8_t expected_1[] = {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,0,11,
                            4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,0,0,0,0,0,0,0,41};
    uint8_t expected_2[] = {4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,0,0,0,0,0,0,0,41,
                            1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,0,11}; // Order of SigTags depends on cache state; both considered correct

    // Normal operation
    mtllib_buffer_initialize(&option_data, 3*sigtag_len, NULL);
    unit_assert(ladder_cache_build_sigtag(lc, hash_size, &signer_names[0], option_data) == 0);
    unit_assert(mtllib_buffer_in_use(option_data) == 2*sigtag_len);
    unit_assert((memcmp(mtllib_buffer_data_ptr(option_data), expected_1, 2*sigtag_len) == 0) || (memcmp(mtllib_buffer_data_ptr(option_data), expected_2, 2*sigtag_len) == 0));
    mtllib_buffer_free(option_data);

    // Truncated buffer
    mtllib_buffer_initialize(&option_data, 1.5*sigtag_len, NULL);
    unit_assert(ladder_cache_build_sigtag(lc, hash_size, &signer_names[0], option_data) == 0);
    unit_assert(mtllib_buffer_in_use(option_data) == 1*sigtag_len);
    unit_assert((memcmp(mtllib_buffer_data_ptr(option_data), expected_1, 1*sigtag_len) == 0) || (memcmp(mtllib_buffer_data_ptr(option_data), expected_2, 1*sigtag_len) == 0));
    mtllib_buffer_free(option_data);

    mtllib_buffer_initialize(&option_data, 0.5*sigtag_len, NULL);
    unit_assert(ladder_cache_build_sigtag(lc, hash_size, &signer_names[0], option_data) == 0);
    unit_assert(mtllib_buffer_in_use(option_data) == 0);
    mtllib_buffer_free(option_data);

    // No cached ladder found
    mtllib_buffer_initialize(&option_data, 3*sigtag_len, NULL);
    unit_assert(ladder_cache_build_sigtag(lc, hash_size, &signer_names[3], option_data) == 0);
    unit_assert(mtllib_buffer_in_use(option_data) == 0);
    mtllib_buffer_free(option_data);


    // Null checks
    mtllib_buffer_initialize(&option_data, 3*sigtag_len, NULL);
    unit_assert(ladder_cache_build_sigtag(NULL, hash_size, &signer_names[0], option_data) == 1);
    unit_assert(ladder_cache_build_sigtag(lc, 0, &signer_names[0], option_data) == 1);
    unit_assert(ladder_cache_build_sigtag(lc, hash_size, NULL, option_data) == 1);
    unit_assert(ladder_cache_build_sigtag(lc, hash_size, &signer_names[0], NULL) == 1);
    unit_assert(mtllib_buffer_in_use(option_data) == 0);
    mtllib_buffer_free(option_data);

}


/**
 * Test key binding, wildcard ambiguity, external/internal equality, rung
 * coverage and query-local ladder retention.
 */
static void
test_ladder_cache_binding_and_local(void)
{
    struct ladder_cache *lc = NULL;
    MTLLIB_BUFFER *ladder1 = test_ladder_cache_setup_ladder(1);
    MTLLIB_BUFFER *ladder2 = test_ladder_cache_setup_ladder(2);
    MTLLIB_BUFFER ext;
    SERIESID sid;
    size_t hash_size = 16;
    struct domain_name signer_name;
    char labels[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    unsigned char key1[LADDER_CACHE_KEY_HASH_LEN] = {1};
    unsigned char key2[LADDER_CACHE_KEY_HASH_LEN] = {2};
    struct mtl_ladder_list list;
    struct regional* region;
    MTLLIB_BUFFER* found;

    signer_name.length = sizeof(labels);
    memcpy(signer_name.labels, labels, signer_name.length);
    lc = ladder_cache_adjust(lc, ladder_cache_cfg);
    unit_assert(lc != NULL);

    unit_assert(ladder_cache_update(lc, ladder1, hash_size, &signer_name, key1) == 1);
    memset(&ext, 0, sizeof(ext));
    ext.buffer_type = MTLLIB_EXTERNAL_BUFFER;
    ext.buffer_data = ladder1->buffer_data;
    ext.buffer_length = ladder1->buffer_length;
    ext.buffer_position = ladder1->buffer_position;
    unit_assert(ladder_cache_is_ladder_equal(&ext, ladder1) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, &ext, hash_size, &signer_name, key1) == 1);
    unit_assert(ladder_cache_ladder_exists(lc, &ext, hash_size, &signer_name, key2) == 0);

    ladder_buffer_get_sid(ladder1, hash_size, &sid);
    found = ladder_cache_find_ladder(lc, &sid, hash_size, &signer_name, NULL);
    unit_assert(found != NULL);
    unit_assert(ladder_cache_is_ladder_equal(found, ladder1) == 1);
    mtllib_buffer_free(found);
    found = ladder_cache_find_ladder(lc, &sid, hash_size, &signer_name, key1);
    unit_assert(found != NULL);
    unit_assert(ladder_cache_is_ladder_equal(found, ladder1) == 1);
    mtllib_buffer_free(found);

    /* A second ladder for the same SID/signer makes wildcard lookup ambiguous. */
    unit_assert(ladder_cache_update(lc, ladder2, hash_size, &signer_name, key2) == 1);
    unit_assert(ladder_cache_find_ladder(lc, &sid, hash_size, &signer_name, NULL) == NULL);
    found = ladder_cache_find_ladder(lc, &sid, hash_size, &signer_name, key1);
    unit_assert(found != NULL);
    unit_assert(ladder_cache_is_ladder_equal(found, ladder1) == 1);
    mtllib_buffer_free(found);
    found = ladder_cache_find_ladder(lc, &sid, hash_size, &signer_name, key2);
    unit_assert(found != NULL);
    unit_assert(ladder_cache_is_ladder_equal(found, ladder2) == 1);
    mtllib_buffer_free(found);

    unit_assert(ladder_buffer_covers_index(ladder1, hash_size, 0) == 1);
    unit_assert(ladder_buffer_covers_index(ladder1, hash_size, 3) == 1);
    unit_assert(ladder_buffer_covers_index(ladder1, hash_size, 4) == 0);
    unit_assert(ladder_buffer_covers_index(ladder2, hash_size, 4) == 1);
    unit_assert(ladder_buffer_covers_index(ladder2, hash_size, 5) == 1);
    unit_assert(ladder_buffer_covers_index(ladder2, hash_size, 6) == 0);

    region = regional_create();
    unit_assert(region != NULL);
    memset(&list, 0, sizeof(list));
    unit_assert(ladder_local_add(&list, region, ladder1, hash_size, &signer_name, key1) == 1);
    unit_assert(ladder_local_add(&list, region, ladder1, hash_size, &signer_name, key1) == 0);
    unit_assert(ladder_local_exists(&list, ladder1, hash_size, &signer_name, key1) == 1);
    unit_assert(ladder_local_exists(&list, ladder2, hash_size, &signer_name, key1) == 0);
    unit_assert(ladder_local_exists(&list, ladder1, hash_size, &signer_name, key2) == 0);
    regional_destroy(region);

    mtllib_buffer_free(ladder1);
    mtllib_buffer_free(ladder2);
    ladder_cache_delete(lc);
}

struct ladder_thread_arg {
    struct ladder_cache* lc;
    MTLLIB_BUFFER* ladder;
    struct domain_name* signer;
    const unsigned char* key_hash;
    int errors;
    int loops;
};

static void*
test_ladder_cache_thread(void* arg)
{
    struct ladder_thread_arg* a = (struct ladder_thread_arg*)arg;
    SERIESID sid;
    int i;
    if(ladder_buffer_get_sid(a->ladder, 16, &sid) != 0) {
        a->errors++;
        return NULL;
    }
    for(i = 0; i < a->loops; i++) {
        MTLLIB_BUFFER* found;
        if(ladder_cache_update(a->lc, a->ladder, 16, a->signer,
                a->key_hash) == 0)
            a->errors++;
        if(!ladder_cache_ladder_exists(a->lc, a->ladder, 16, a->signer,
                a->key_hash))
            a->errors++;
        found = ladder_cache_find_ladder(a->lc, &sid, 16, a->signer,
            a->key_hash);
        if(found == NULL)
            a->errors++;
        else
            mtllib_buffer_free(found);
    }
    return NULL;
}

static void
test_ladder_cache_concurrent(void)
{
    struct ladder_cache* lc = NULL;
    MTLLIB_BUFFER* ladder1 = test_ladder_cache_setup_ladder(1);
    MTLLIB_BUFFER* ladder2 = test_ladder_cache_setup_ladder(2);
    struct domain_name signer;
    char labels[] = {3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0};
    unsigned char key1[LADDER_CACHE_KEY_HASH_LEN] = {3};
    unsigned char key2[LADDER_CACHE_KEY_HASH_LEN] = {4};
    pthread_t threads[4];
    struct ladder_thread_arg args[4];
    int i;

    signer.length = sizeof(labels);
    memcpy(signer.labels, labels, signer.length);
    lc = ladder_cache_adjust(lc, ladder_cache_cfg);
    unit_assert(lc != NULL);
    for(i = 0; i < 4; i++) {
        args[i].lc = lc;
        args[i].ladder = (i & 1) ? ladder2 : ladder1;
        args[i].signer = &signer;
        args[i].key_hash = (i & 1) ? key2 : key1;
        args[i].errors = 0;
        args[i].loops = 100;
        unit_assert(pthread_create(&threads[i], NULL,
            test_ladder_cache_thread, &args[i]) == 0);
    }
    for(i = 0; i < 4; i++) {
        pthread_join(threads[i], NULL);
        unit_assert(args[i].errors == 0);
    }
    unit_assert(test_ladder_cache_count_nodes(lc) == 2);
    mtllib_buffer_free(ladder1);
    mtllib_buffer_free(ladder2);
    ladder_cache_delete(lc);
}

/** test post-quantum MTL code */
void ladder_cache_test(void)
{
    ladder_cache_cfg = config_create();
    uint8_t test_id = 0;

    unit_show_feature("MTL Ladder Cache");
    test_ladder_cache_create_delete();
    test_ladder_cache_adjust();
    test_ladder_cache_clear();
    test_ladder_cache_is_ladder_equal();
    test_ladder_cache_compare();
    test_ladder_cache_key_free();
    test_ladder_cache_data_free();
    test_ladder_cache_ladder_exists();
    test_ladder_cache_touch();
    test_ladder_cache_sizefunc();
    test_ladder_cache_find_ladder();
    test_ladder_cache_update();
    test_ladder_cache_full_operation();
    test_ladder_cache_sigtag();
    test_ladder_cache_binding_and_local();
    test_ladder_cache_concurrent();
    
    config_delete(ladder_cache_cfg);
}
#else /* !PQC_ALGO_MTL_ENABLED */
#include "testcode/unitmain.h"

void
ladder_cache_test(void)
{
}

#endif /* PQC_ALGO_MTL_ENABLED */
