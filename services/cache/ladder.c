/*
 * services/cache/ladder.c - MTL ladder caching functions.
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
 * This file contains the ladder cache.
 */
#include "config.h"
#include <string.h>
#include "services/cache/ladder.h"
#include "sldns/rrdef.h"
#include "util/storage/slabhash.h"
#include "util/config_file.h"
#include "util/data/packed_rrset.h"
#include "util/data/msgreply.h"
#include "util/data/msgparse.h"
#include "util/data/dname.h"
#include "util/regional.h"
#include "util/alloc.h"
#include "util/net_help.h"
#include "util/storage/lookup3.h"
#include "util/regional.h"
#include "validator/val_secalgo.h"

#ifdef PQC_ALGO_MTL_ENABLED
#include <mtllib/mtl.h>
#include <mtllib/mtllib_buffer.h>
#include "validator/val_pqalgo.h"
#endif
#include <time.h>

/**
 * Create ladder cache
 * @param cfg: config settings or NULL for defaults.
 * @return: pointer to the cache that was created or NULL if the
 *         cache could not be created.
 */
struct ladder_cache *ladder_cache_create(struct config_file *cfg)
{
	if (cfg == NULL)
	{
		return NULL;
	}

	size_t slabs = (cfg ? cfg->ladder_cache_slabs : HASH_DEFAULT_SLABS);
	size_t startarray = HASH_DEFAULT_STARTARRAY;
	size_t maxmem = (cfg ? cfg->ladder_cache_size : HASH_DEFAULT_MAXMEM);

	struct ladder_cache *l = (struct ladder_cache *)slabhash_create(slabs,
											 startarray,
											 maxmem,
											 ladder_cache_sizefunc,
											 ladder_cache_compare,
											 ladder_cache_key_free,
											 ladder_cache_data_free,
											 NULL);
	return l;
}

/**
 * Delete the ladder cache record
 * @param r: rrset cache to delete.
 */
void ladder_cache_delete(struct ladder_cache *l)
{
	if (l)
	{
		slabhash_delete(&l->table);
	}
}

/**
 * Adjust settings of the cache to settings from the config file.
 * May purge the cache. May recreate the cache.
 * There may be no threading or use by other threads.
 * @param l: ladder cache to adjust (like realloc).
 * @param cfg: config settings or NULL for defaults.
 * @return pointer to the cache or NULL if the cache could not be created.
 */
struct ladder_cache *ladder_cache_adjust(struct ladder_cache *l,
										 struct config_file *cfg)
{
	if (cfg == NULL)
	{
		return NULL;
	}

	if (!l || !cfg ||
		!slabhash_is_size(&l->table, cfg->ladder_cache_size, cfg->ladder_cache_slabs))
	{
		ladder_cache_delete(l);
		l = ladder_cache_create(cfg);
	}
	return l;
}

#ifdef PQC_ALGO_MTL_ENABLED
/**
 * Get the SID from the specific ladder buffer
 *
 * @param ladder_buff: reference ladder buffer pointer
 * @param hash_size: length in bytes of the hash (aka security parameter)
 * @param sid: pointer to the Series ID structure allocated for the SID
 * @return: 0 on success or 1 on failure
 */
int ladder_buffer_get_sid(MTLLIB_BUFFER* ladder_buff, size_t hash_size, SERIESID* sid)
{
	uint8_t* data_ptr = NULL;

	if((ladder_buff == NULL) || (hash_size == 0) || (sid == NULL)  || (ladder_buff->buffer_position < (hash_size * 2) + 4)) {
		return 1;
	}

	sid->length = hash_size * 2;
	data_ptr = ladder_buff->buffer_data;
	memcpy(&sid->id[0], &data_ptr[2], hash_size * 2);
	return 0;
}

/**
 * Get the maximum covered index from the specific ladder buffer
 *
 * @param ladder_buff: reference ladder buffer pointer
 * @param hash_size: length in bytes of the hash (aka security parameter)
 * @param right_index: pointer to fill with the index value
 * @return: 0 on success or 1 on failure
 */
int ladder_buffer_get_right_index(MTLLIB_BUFFER* ladder_buff, size_t hash_size, MTL_INDEX *right_index)
{
	uint8_t* rungs_start = NULL;
	size_t header_len = 2 + (2*hash_size) + 2; // Flags | SID | Rung_Count
	uint16_t rung_count = 0;
	size_t rung_size = (2*MTL_INDEX_LEN) + hash_size; // Size of a single rung: left_index | right_index | hash

	if((ladder_buff == NULL) || (hash_size == 0) || (right_index == NULL)  || (mtllib_buffer_in_use(ladder_buff) < header_len)) {
		return 1;
	}
	*right_index = 0;

	rungs_start = mtllib_buffer_data_ptr(ladder_buff) + header_len;
	bytes_to_uint16(rungs_start - 2, &rung_count);
	if (rung_count == 0) {
		return 1;
	}
	if (mtllib_buffer_in_use(ladder_buff) < header_len + rung_count * ((2 * MTL_INDEX_LEN) + hash_size)) {
		return 1;
	}

	uint16_t i;
	MTL_INDEX rung_right_index; // right index of the current rung
	for (i = 0; i < rung_count; i++) {
		bytes_to_mtl_index(rungs_start + (i * rung_size) + MTL_INDEX_LEN, &rung_right_index);
		if (rung_right_index > *right_index) {
			*right_index = rung_right_index;
		}
	}
		
	return 0;
}


int ladder_buffer_covers_index(MTLLIB_BUFFER* ladder_buff, size_t hash_size,
	MTL_INDEX leaf_index)
{
	uint8_t* data;
	size_t header_len, rung_size, rung_count, i;
	uint16_t flags, count;

	if(ladder_buff == NULL || hash_size == 0 || hash_size > 32 ||
	   ladder_buff->buffer_data == NULL)
		return 0;
	data = ladder_buff->buffer_data;
	header_len = 2 + (2 * hash_size) + 2;
	if(ladder_buff->buffer_position < header_len)
		return 0;
	bytes_to_uint16(data, &flags);
	if(flags != 0)
		return 0;
	bytes_to_uint16(data + header_len - 2, &count);
	if(count == 0)
		return 0;
	rung_count = count;
	rung_size = (2 * MTL_INDEX_LEN) + hash_size;
	if(rung_count > (ladder_buff->buffer_position - header_len) / rung_size)
		return 0;
	for(i = 0; i < rung_count; i++) {
		uint8_t* rung = data + header_len + (i * rung_size);
		MTL_INDEX left, right;
		bytes_to_mtl_index(rung, &left);
		bytes_to_mtl_index(rung + MTL_INDEX_LEN, &right);
		if(left > right)
			return 0;
		if(i > 0) {
			MTL_INDEX prev_left, prev_right;
			uint8_t* prev = data + header_len + ((i - 1) * rung_size);
			bytes_to_mtl_index(prev, &prev_left);
			bytes_to_mtl_index(prev + MTL_INDEX_LEN, &prev_right);
			if(left <= prev_right)
				return 0;
			(void)prev_left;
		}
		if(leaf_index >= left && leaf_index <= right)
			return 1;
	}
	return 0;
}

/**
 * Update or insert a ladder in the ladder cache for future use.
 * Will lookup the ladder to see if it is in the cache and then
 * perform an update if necessary.
 *
 * @param l: the ladder cache.
 * @param ladder_buff: reference ladder buffer pointer
 * @param hash_size: length in bytes of the hash (aka security parameter)
 * @return: true if the passed reference is updated,
 *          false if it is unchanged.
 */
static int
ladder_cache_key_init(struct ladder_cache_key *key, MTLLIB_BUFFER *ladder_buff,
	size_t hash_size, struct domain_name *signer_name,
	const uint8_t *key_hash)
{
	if (key == NULL || ladder_buff == NULL || hash_size == 0 ||
	    signer_name == NULL || key_hash == NULL ||
	    ladder_buff->buffer_data == NULL ||
	    ladder_buff->buffer_position == 0 ||
	    ladder_buff->buffer_position > ladder_buff->buffer_length)
		return 0;
	memset(key, 0, sizeof(*key));
	if (ladder_buffer_get_sid(ladder_buff, hash_size, &key->sid) != 0)
		return 0;
	if (signer_name->length == 0 ||
	    signer_name->length > sizeof(key->signer_name.labels))
		return 0;
	key->signer_name.length = signer_name->length;
	memcpy(key->signer_name.labels, signer_name->labels, signer_name->length);
	memcpy(key->key_hash, key_hash, LADDER_CACHE_KEY_HASH_LEN);
	secalgo_hash_sha256(ladder_buff->buffer_data,
		ladder_buff->buffer_position, key->tail_hash);
	return 1;
}

static hashvalue_type
ladder_cache_bin_hash(const struct ladder_cache_key *key)
{
	/* Keep all ladders for one signer name in the same slab/bin so the
	 * SigTag builder and condensed-signature lookup can find every key
	 * and tail for that signer. */
	return hashlittle(key->signer_name.labels, key->signer_name.length, 0xaa);
}

int ladder_cache_update(struct ladder_cache *l, MTLLIB_BUFFER* ladder_buff,
	size_t hash_size, struct domain_name *signer_name, const uint8_t *key_hash)
{
	struct ladder_cache_key lookup_key;
	struct ladder_cache_key *key = NULL;
	struct lruhash_entry *e = NULL;
	MTLLIB_BUFFER *new_rec = NULL;
	hashvalue_type h;

	if (l == NULL || !ladder_cache_key_init(&lookup_key, ladder_buff,
			hash_size, signer_name, key_hash))
		return 0;

	h = ladder_cache_bin_hash(&lookup_key);
	e = slabhash_lookup(&l->table, h, &lookup_key, 0);
	if (e != NULL) {
		int equal = ladder_cache_is_ladder_equal(ladder_buff,
			(MTLLIB_BUFFER *)e->data);
		lock_rw_unlock(&e->lock);
		if (equal)
			return 2;
	}

	key = calloc(1, sizeof(struct ladder_cache_key));
	if (key == NULL)
		return 2;
	lock_rw_init(&key->entry.lock);
	key->entry.hash = h;
	key->entry.key = key;
	key->entry.data = NULL;
	key->sid = lookup_key.sid;
	key->signer_name = lookup_key.signer_name;
	memcpy(key->key_hash, lookup_key.key_hash, sizeof(key->key_hash));
	memcpy(key->tail_hash, lookup_key.tail_hash, sizeof(key->tail_hash));

	if (mtllib_buffer_initialize(&new_rec, ladder_buff->buffer_position,
			NULL) != MTLLIB_OK) {
		lock_rw_destroy(&key->entry.lock);
		free(key);
		return 2;
	}
	memcpy(new_rec->buffer_data, ladder_buff->buffer_data,
		ladder_buff->buffer_position);
	new_rec->buffer_position = ladder_buff->buffer_position;
	key->entry.data = new_rec;
	slabhash_insert(&l->table, h, &key->entry, new_rec, NULL);
	return 1;
}

int ladder_cache_ladder_exists(struct ladder_cache *l, MTLLIB_BUFFER *ref,
	size_t hash_size, struct domain_name *signer_name,
	const uint8_t *key_hash)
{
	struct ladder_cache_key lookup_key;
	struct lruhash_entry *e = NULL;
	int found = 0;

	if (l == NULL || !ladder_cache_key_init(&lookup_key, ref, hash_size,
			signer_name, key_hash))
		return 0;
	e = slabhash_lookup(&l->table, ladder_cache_bin_hash(&lookup_key),
		&lookup_key, 0);
	if (e != NULL) {
		found = ladder_cache_is_ladder_equal(ref,
			(MTLLIB_BUFFER *)e->data);
		lock_rw_unlock(&e->lock);
	}
	return found;
}

struct ladder_copy_node {
	MTLLIB_BUFFER* ladder;
	struct ladder_copy_node* next;
};

struct ladder_verify_args {
	SERIESID sid;
	struct domain_name signer_name;
	uint8_t key_hash[LADDER_CACHE_KEY_HASH_LEN];
	struct ladder_copy_node* copies;
	int candidates;
};

static int
ladder_key_matches(const struct ladder_cache_key* key, const SERIESID* sid,
	const struct domain_name* signer_name, const uint8_t* key_hash)
{
	if (key->sid.length != sid->length ||
	    memcmp(key->sid.id, sid->id, sid->length) != 0 ||
	    key->signer_name.length != signer_name->length ||
	    memcmp(key->signer_name.labels, signer_name->labels,
		signer_name->length) != 0)
		return 0;
	if (key_hash != NULL &&
	    memcmp(key->key_hash, key_hash, LADDER_CACHE_KEY_HASH_LEN) != 0)
		return 0;
	return 1;
}

static MTLLIB_BUFFER*
ladder_buffer_copy(const MTLLIB_BUFFER* src)
{
	MTLLIB_BUFFER* copy = NULL;
	if (src == NULL || src->buffer_data == NULL ||
	    src->buffer_position == 0 ||
	    src->buffer_position > src->buffer_length)
		return NULL;
	if (mtllib_buffer_initialize(&copy, src->buffer_position, NULL) !=
	    MTLLIB_OK)
		return NULL;
	memcpy(copy->buffer_data, src->buffer_data, src->buffer_position);
	copy->buffer_position = src->buffer_position;
	return copy;
}

static void
ladder_copy_list_free(struct ladder_copy_node* list)
{
	while (list != NULL) {
		struct ladder_copy_node* next = list->next;
		if (list->ladder != NULL)
			mtllib_buffer_free(list->ladder);
		free(list);
		list = next;
	}
}

static void
ladder_cache_verify_cb(struct lruhash_entry* e, void* arg)
{
	struct ladder_verify_args* a = (struct ladder_verify_args*)arg;
	struct ladder_cache_key* key;
	struct ladder_copy_node* node;
	MTLLIB_BUFFER* copy;

	if (a == NULL || e == NULL || e->key == NULL || e->data == NULL)
		return;
	key = (struct ladder_cache_key*)e->key;
	if (!ladder_key_matches(key, &a->sid, &a->signer_name, a->key_hash))
		return;
	copy = ladder_buffer_copy((MTLLIB_BUFFER*)e->data);
	if (copy == NULL)
		return;
	node = (struct ladder_copy_node*)malloc(sizeof(*node));
	if (node == NULL) {
		mtllib_buffer_free(copy);
		return;
	}
	node->ladder = copy;
	node->next = a->copies;
	a->copies = node;
	a->candidates++;
}

int ladder_cache_verify_condensed(struct ladder_cache *l, SERIESID* sid,
	size_t hash_size, struct domain_name *signer_name,
	const uint8_t *key_hash, MTLLIB_CTX *ctx, MTLLIB_BUFFER *msg,
	MTLLIB_BUFFER *sig, MTLLIB_BUFFER **matched, int *attempted,
	struct module_env *env)
{
	struct ladder_verify_args args;
	struct lruhash *table;
	struct ladder_copy_node* node;
	int found = 0;
	int tried = 0;

	if (matched != NULL)
		*matched = NULL;
	if (attempted != NULL)
		*attempted = 0;
	if (l == NULL || sid == NULL || hash_size == 0 ||
	    signer_name == NULL || signer_name->length == 0 ||
	    signer_name->length > sizeof(args.signer_name.labels) ||
	    key_hash == NULL || ctx == NULL || msg == NULL || sig == NULL)
		return 0;
	memset(&args, 0, sizeof(args));
	args.sid = *sid;
	args.signer_name.length = signer_name->length;
	memcpy(args.signer_name.labels, signer_name->labels,
		signer_name->length);
	memcpy(args.key_hash, key_hash, LADDER_CACHE_KEY_HASH_LEN);
	table = slabhash_gettable(&l->table,
		hashlittle(signer_name->labels, signer_name->length, 0xaa));
	lruhash_traverse(table, 0, ladder_cache_verify_cb, &args);
	for (node = args.copies; node != NULL; node = node->next) {
		if (!pqalgo_mtl_charge_attempt(env))
			break;
		tried++;
		if (mtllib_verify(ctx, msg, sig, node->ladder, NULL) ==
		    MTLLIB_OK) {
			found = 1;
			if (matched != NULL) {
				*matched = node->ladder;
				node->ladder = NULL;
			}
			break;
		}
	}
	ladder_copy_list_free(args.copies);
	if (attempted != NULL)
		*attempted = tried;
	if (found)
		return 1;
	return args.candidates > 0 ? -1 : 0;
}

struct ladder_find_args {
	struct ladder_cache_key lookup_key;
	const uint8_t* key_hash;
	MTLLIB_BUFFER* result;
	int matches;
};

static void
ladder_cache_find_cb(struct lruhash_entry *e, void *arg)
{
	struct ladder_find_args *a = (struct ladder_find_args *)arg;
	struct ladder_cache_key *key;

	if (a == NULL || e == NULL || e->key == NULL || e->data == NULL)
		return;
	key = (struct ladder_cache_key *)e->key;
	if (!ladder_key_matches(key, &a->lookup_key.sid,
		&a->lookup_key.signer_name, a->key_hash))
		return;
	a->matches++;
	if (a->key_hash != NULL) {
		if (a->result == NULL)
			a->result = ladder_buffer_copy((MTLLIB_BUFFER *)e->data);
		return;
	}
	/* Without a key hash only a unique ladder is unambiguous. */
	if (a->matches == 1) {
		a->result = ladder_buffer_copy((MTLLIB_BUFFER *)e->data);
	} else {
		if (a->result != NULL) {
			mtllib_buffer_free(a->result);
			a->result = NULL;
		}
	}
}

MTLLIB_BUFFER*
ladder_cache_find_ladder(struct ladder_cache *l, SERIESID* sid,
	size_t hash_size, struct domain_name *signer_name,
	const uint8_t *key_hash)
{
	struct ladder_find_args args;
	struct lruhash *table;

	if (l == NULL || sid == NULL || hash_size == 0 ||
	    signer_name == NULL || signer_name->length == 0 ||
	    signer_name->length > sizeof(args.lookup_key.signer_name.labels))
		return NULL;
	memset(&args, 0, sizeof(args));
	args.lookup_key.sid = *sid;
	args.lookup_key.signer_name.length = signer_name->length;
	memcpy(args.lookup_key.signer_name.labels, signer_name->labels,
		signer_name->length);
	args.key_hash = key_hash;
	table = slabhash_gettable(&l->table,
		hashlittle(signer_name->labels, signer_name->length, 0xaa));
	lruhash_traverse(table, 0, ladder_cache_find_cb, &args);
	if (args.key_hash == NULL && args.matches > 1 && args.result != NULL) {
		mtllib_buffer_free(args.result);
		args.result = NULL;
	}
	return args.result;
}

int ladder_local_add(struct mtl_ladder_list* list, struct regional* region,
	MTLLIB_BUFFER* ladder_buff, size_t hash_size,
	struct domain_name* signer_name, const uint8_t* key_hash)
{
	struct ladder_cache_key k;
	struct mtl_ladder_entry* e;
	uint8_t* data;

	if (list == NULL || region == NULL || ladder_buff == NULL ||
	    !ladder_cache_key_init(&k, ladder_buff, hash_size, signer_name,
		key_hash))
		return 0;
	for (e = list->head; e != NULL; e = e->next) {
		if (e->sid.length == k.sid.length &&
		    memcmp(e->sid.id, k.sid.id, k.sid.length) == 0 &&
		    e->signer_name.length == k.signer_name.length &&
		    memcmp(e->signer_name.labels, k.signer_name.labels,
			k.signer_name.length) == 0 &&
		    memcmp(e->key_hash, k.key_hash,
			LADDER_CACHE_KEY_HASH_LEN) == 0 &&
		    memcmp(e->tail_hash, k.tail_hash,
			LADDER_CACHE_TAIL_HASH_LEN) == 0)
			return 0;
	}
	e = (struct mtl_ladder_entry*)regional_alloc(region, sizeof(*e));
	if (e == NULL)
		return 0;
	memset(e, 0, sizeof(*e));
	data = (uint8_t*)regional_alloc(region, ladder_buff->buffer_position);
	if (data == NULL)
		return 0;
	memcpy(data, ladder_buff->buffer_data, ladder_buff->buffer_position);
	e->sid = k.sid;
	e->signer_name = k.signer_name;
	memcpy(e->key_hash, k.key_hash, LADDER_CACHE_KEY_HASH_LEN);
	memcpy(e->tail_hash, k.tail_hash, LADDER_CACHE_TAIL_HASH_LEN);
	e->ladder_len = ladder_buff->buffer_position;
	e->ladder_data = data;
	e->next = list->head;
	list->head = e;
	return 1;
}

int ladder_local_exists(struct mtl_ladder_list* list, MTLLIB_BUFFER* ladder_buff,
	size_t hash_size, struct domain_name* signer_name,
	const uint8_t* key_hash)
{
	struct ladder_cache_key k;
	struct mtl_ladder_entry* e;

	if (list == NULL || ladder_buff == NULL ||
	    !ladder_cache_key_init(&k, ladder_buff, hash_size, signer_name,
		key_hash))
		return 0;
	for (e = list->head; e != NULL; e = e->next) {
		if (e->sid.length == k.sid.length &&
		    memcmp(e->sid.id, k.sid.id, k.sid.length) == 0 &&
		    e->signer_name.length == k.signer_name.length &&
		    memcmp(e->signer_name.labels, k.signer_name.labels,
			k.signer_name.length) == 0 &&
		    memcmp(e->key_hash, k.key_hash,
			LADDER_CACHE_KEY_HASH_LEN) == 0 &&
		    memcmp(e->tail_hash, k.tail_hash,
			LADDER_CACHE_TAIL_HASH_LEN) == 0)
			return 1;
	}
	return 0;
}

int ladder_local_verify_condensed(struct mtl_ladder_list* list, SERIESID* sid,
	struct domain_name* signer_name, const uint8_t* key_hash,
	MTLLIB_CTX* ctx, MTLLIB_BUFFER* msg, MTLLIB_BUFFER* sig,
	int* candidates, struct module_env* env,
	const uint8_t** matched_data, size_t* matched_len)
{
	struct mtl_ladder_entry* e;
	int tried = 0;

	if (matched_data != NULL)
		*matched_data = NULL;
	if (matched_len != NULL)
		*matched_len = 0;
	if (list == NULL || sid == NULL || signer_name == NULL ||
	    key_hash == NULL || ctx == NULL || msg == NULL || sig == NULL)
		return 0;
	for (e = list->head; e != NULL; e = e->next) {
		MTLLIB_BUFFER view;
		if (e->sid.length != sid->length ||
		    memcmp(e->sid.id, sid->id, sid->length) != 0 ||
		    e->signer_name.length != signer_name->length ||
		    memcmp(e->signer_name.labels, signer_name->labels,
			signer_name->length) != 0 ||
		    memcmp(e->key_hash, key_hash,
			LADDER_CACHE_KEY_HASH_LEN) != 0)
			continue;
		if (!pqalgo_mtl_charge_attempt(env))
			break;
		tried++;
		memset(&view, 0, sizeof(view));
		view.buffer_type = MTLLIB_EXTERNAL_BUFFER;
		view.buffer_data = e->ladder_data;
		view.buffer_length = e->ladder_len;
		view.buffer_position = e->ladder_len;
		if (mtllib_verify(ctx, msg, sig, &view, NULL) == MTLLIB_OK) {
			if (candidates != NULL)
				*candidates += tried;
			if (matched_data != NULL)
				*matched_data = e->ladder_data;
			if (matched_len != NULL)
				*matched_len = e->ladder_len;
			return 1;
		}
	}
	if (candidates != NULL)
		*candidates += tried;
	return 0;
}

#endif

/**
 * Clear the ladder cache entries
 *
 * @param l: the ladder cache.
 * @return: None
 */
void ladder_cache_clear(struct ladder_cache *l)
{
	if (l) {
		slabhash_clear(&l->table);
	}
}

#ifdef PQC_ALGO_MTL_ENABLED
/**
 * Update the LRU access for a given ladder reference
 *
 * @param l: the ladder cache.
 * @param ref: reference ladder buffer pointer
 * @param e: Pointer to the entry in the LRU cache.
 * @return: 0 on success or 1 on failure
 */
int ladder_cache_touch(struct ladder_cache *l, MTLLIB_BUFFER *ref,
						struct lruhash_entry *e, size_t hash_size)
{
	if ((ref == NULL) || (l == NULL) || (e == NULL) || (e->key) == NULL)
	{
		return 1;
	}

	struct ladder_cache_key *cache_key = e->key;
	if (cache_key == NULL) {
		return 1;
	}
	struct lruhash *table = slabhash_gettable(&l->table, e->hash);
	/*
	 * This leads to locking problems, deadlocks, if the caller is
	 * holding any other rrset lock.
	 * Because a lookup through the hashtable does:
	 *	tablelock -> entrylock  (for that entry caller holds)
	 * And this would do
	 *	entrylock(already held) -> tablelock
	 * And if two threads do this, it results in deadlock.
	 * So, the caller must not hold entrylock.
	 */
	lock_quick_lock(&table->lock);
	lock_rw_rdlock(&e->lock);
	lru_touch(table, e);
	lock_rw_unlock(&e->lock);
	lock_quick_unlock(&table->lock);

	return 0;
}

/**
 * Function that calculates the size of the record in the cache
 *
 * @param key: pointer to the cache key record
 * @param data: pointer to the cache data record
 * @return: returns the size of the cache record
 */
size_t
ladder_cache_sizefunc(void *key, void *data)
{
	if ((key == NULL) || (data == NULL))
	{
		return 0;
	}

	// The memory size of a ladder is the lruhash entry
	size_t cache_entry_size = sizeof(struct ladder_cache_key);

	// Plus the expiration and Ladder records
	cache_entry_size += sizeof(MTLLIB_BUFFER);

	// Plus the rung data
	MTLLIB_BUFFER *ladder = (MTLLIB_BUFFER *)data;
	cache_entry_size += ladder->buffer_position;

	// Plus the size of the memory locks
	cache_entry_size += lock_get_mem(
		&((struct ladder_cache_key*)key)->entry.lock);

	return cache_entry_size;
}

/**
 * Function that compares two cache keys to see if they are equal
 *
 * @param k1: pointer to the first cache key record
 * @param k2: pointer to the second cache key record
 * @return: 0 if equal, -1 if k1 is after k2, and 1 if k1 is before k2
 */
int ladder_cache_compare(void *k1, void *k2)
{
	struct ladder_cache_key *key1 = (struct ladder_cache_key *)k1;
	struct ladder_cache_key *key2 = (struct ladder_cache_key *)k2;
	int x;

	// NULL is considered the last key, but is not equal to itself
	if (key1 == NULL)
	{
		return -1;
	}
	if (key2 == NULL)
	{
		return 1;
	}

	// Longer SIDs come first
	if (key1->sid.length < key2->sid.length)
	{
		return -1;
	}
	if (key1->sid.length > key2->sid.length)
	{
		return 1;
	}

	// Lexicographically earlier SIDs come later
	for (uint16_t i = 0; i < key1->sid.length; i++)
	{
		if (key1->sid.id[i] < key2->sid.id[i])
		{
			return -1;
		}
		if (key1->sid.id[i] > key2->sid.id[i])
		{
			return 1;
		}
	}

	// If SIDs match, check the signers' names using the same rules
	if (key1->signer_name.length != key2->signer_name.length)
	{
		return key1->signer_name.length < key2->signer_name.length ? -1 : 1;
	}
	if( (x = memcmp(key1->signer_name.labels, key2->signer_name.labels, key1->signer_name.length)) != 0 ) {
		return x < 0 ? -1 : 1;
	}

	if (memcmp(key1->key_hash, key2->key_hash,
		sizeof(key1->key_hash)) != 0) {
		return memcmp(key1->key_hash, key2->key_hash,
			sizeof(key1->key_hash)) < 0 ? -1 : 1;
	}
	if (memcmp(key1->tail_hash, key2->tail_hash,
		sizeof(key1->tail_hash)) != 0) {
		return memcmp(key1->tail_hash, key2->tail_hash,
			sizeof(key1->tail_hash)) < 0 ? -1 : 1;
	}
	// If SIDs, signer names, key and tail hashes match, the keys are equal
	return 0;
}

/**
 * Function that frees a ladder cache key object
 *
 * @param key: pointer to the cache key record
 * @param userdata: optional user data parameter
 * @return: None.
 */
void ladder_cache_key_free(void *key, void *ATTR_UNUSED(userdata))
{
	struct ladder_cache_key *tmp_key = NULL;

	if(key != NULL) {
		tmp_key = (struct ladder_cache_key*)key;
		lock_rw_destroy(&tmp_key->entry.lock);
		free(tmp_key);
	}
}

/**
 * Function that frees a ladder cache data object
 *
 * @param data: pointer to the cached record data block
 * @param userdata: optional user data parameter
 * @return: None.
 */
void ladder_cache_data_free(void *data, void *ATTR_UNUSED(userdata))
{
	if (data != NULL)
	{
	mtllib_buffer_free((MTLLIB_BUFFER *)data);
	}
}

/**
 * Compare two ladders and signals if they are the same
 * @param ladder_one: Pointer to the first ladder.
 * @param ladder_two: Pointer to the second ladder
 * @return 1 if they match and 0 if not
 */
uint8_t
ladder_cache_is_ladder_equal(MTLLIB_BUFFER *ladder_one, MTLLIB_BUFFER *ladder_two)
{
	if ((ladder_one == NULL) || (ladder_two == NULL) ||
        (ladder_one->buffer_position > ladder_one->buffer_length) ||
        (ladder_two->buffer_position > ladder_two->buffer_length))
	{
		return 0;
	}

	if(ladder_one->buffer_data == NULL || ladder_two->buffer_data == NULL ||
	   ladder_one->buffer_position != ladder_two->buffer_position) {
		return 0;
	}

	if(memcmp(ladder_one->buffer_data, ladder_two->buffer_data, ladder_one->buffer_position) == 0) {
		return 1;
	}

	return 0;
}


/* args structure to pass into ladder_cache_sigtag_add_matching function pointer */
struct ladder_cache_sigtag_add_matching_args {
	size_t hash_size;
	struct domain_name *signer_name;
	MTLLIB_BUFFER *option_data;
};

/**
 * Function pointer for use in ladder_cache_build_sigtag -- add (SID|right_index) for each matching entry found
 * @param hash_size: length in bytes of the hash (aka security parameter)
 * @param signer_name: signer name to match against
 * @param option_data: buffer to append to
 * @return: None
 */
static void ladder_cache_sigtag_add_matching(struct lruhash_entry *e, void *args_ptr) {
	if ( (e == NULL) || (args_ptr == NULL) ) {
		return;
	}

	struct ladder_cache_sigtag_add_matching_args *args = args_ptr;
	if ( (args->hash_size == 0) || (args->signer_name == NULL) || (args->option_data == NULL) ) {
		return;
	}

	struct ladder_cache_key *key = e->key;
	MTLLIB_BUFFER *ladder_buffer = e->data;
	if ( (key == NULL) || (ladder_buffer == NULL) ) {
		return;
	}

#ifdef UNBOUND_DEBUG
	fprintf(stderr, "SIGTAG ...searching for signer: ");
	for(int i=0; i<args->signer_name->length; i++) {
		fprintf(stderr, "%c", args->signer_name->labels[i]);
	}
	fprintf(stderr, "\n");
	fprintf(stderr, "SIGTAG ...found cached signer : ");
	for(int i=0; i<key->signer_name.length; i++) {
		fprintf(stderr, "%c", key->signer_name.labels[i]);
	}
	fprintf(stderr, " ");
	for(int i=0; i<key->sid.length; i++) {
		fprintf(stderr, "%02x", key->sid.id[i]);
	}
	fprintf(stderr, "\n");
	fflush(stderr);
#endif

	// Compare search signer name to signer name of entry
	if (args->signer_name->length != key->signer_name.length) {
		return;
	}
	if (memcmp(args->signer_name->labels, key->signer_name.labels, args->signer_name->length) != 0) {
		return;
	}

	// Match found
	SERIESID sid;
	if(ladder_buffer_get_sid(ladder_buffer, args->hash_size, &sid) != 0) {
		return;
	}

	MTL_INDEX right_index;
	if(ladder_buffer_get_right_index(ladder_buffer, args->hash_size, &right_index) != 0) {
		return;
	}

	unsigned char right_index_buffer[MTL_INDEX_LEN];
	mtl_index_to_bytes(right_index_buffer, right_index);

	if (mtllib_buffer_available(args->option_data) < sid.length + MTL_INDEX_LEN) {
		return;
	}
	
	mtllib_buffer_append(args->option_data, sid.id, sid.length);
	mtllib_buffer_append(args->option_data, right_index_buffer, MTL_INDEX_LEN);
	
	return;



}
/**
 * Construct SigTag OPTION-DATA
 * @param l: the ladder cache
 * @param hash_size: length in bytes of the hash (aka security parameter)
 * @param signer_name: the signer_name for which to search the cache for associated ladders
 * @param option_data: buffer to fill with SigTags
 * @return: 0 on success, 1 on failure. If successful, option-length is in_use(option_data).
 *  If option_data is too small to hold all SigTags, the function will add as many as will fit;
 *  This scenario is still considered a success
 */
uint8_t
ladder_cache_build_sigtag(struct ladder_cache *l, size_t hash_size, struct domain_name *signer_name, MTLLIB_BUFFER *option_data) {
	if ((l == NULL) || (hash_size == 0) || (signer_name == NULL) || (option_data == NULL)) {
		return 1;
	}

	// Find appropriate bin in the hash table
	hashvalue_type h = hashlittle(signer_name->labels, signer_name->length, 0xaa);
	struct lruhash *bin = slabhash_gettable(&l->table, h);

	// Gather SigTags from ladders in bin
	struct ladder_cache_sigtag_add_matching_args args = {
		.hash_size = hash_size,
		.signer_name = signer_name,
		.option_data = option_data,
	};

	lruhash_traverse(bin, 0, ladder_cache_sigtag_add_matching, &args);

	return 0;
}
#else /* !PQC_ALGO_MTL_ENABLED */

size_t
ladder_cache_sizefunc(void *key, void *data)
{
	(void)key;
	(void)data;
	return 0;
}

int
ladder_cache_compare(void *k1, void *k2)
{
	(void)k1;
	(void)k2;
	return 0;
}

void
ladder_cache_key_free(void *key, void *userdata)
{
	(void)key;
	(void)userdata;
}

void
ladder_cache_data_free(void *data, void *userdata)
{
	(void)data;
	(void)userdata;
}

#endif /* PQC_ALGO_MTL_ENABLED */
