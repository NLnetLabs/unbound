#include "val_pqc_algo.h"
#include <string.h>
#include <openssl/obj_mac.h>

static uint16_t
val_algo_read_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

PQC_DNSSEC_ALGOS unbound_pqc_val_algos[] = {
    {"ML-DSA-44",                         18, ALGO_OPENSSL, ENABLED, 1312, 16, LN_ML_DSA_44},
    {"ML-DSA-65",                        100, ALGO_OPENSSL, ENABLED, 1952, 24, LN_ML_DSA_65},
    {"ML-DSA-87",                        101, ALGO_OPENSSL, ENABLED, 2592, 32, LN_ML_DSA_87},
    {"SLH-DSA-SHAKE-128s",               103, ALGO_OPENSSL, ENABLED,  128, 16, LN_SLH_DSA_SHAKE_128s},
    {"MTL-ML-DSA-44",          19,  ALGO_MTLLIB, ENABLED, 1312, 16, "MTL-ML-DSA-44"},
    {"MTL-ML-DSA-65",          110, ALGO_MTLLIB, ENABLED, 1952, 16, "MTL-ML-DSA-65"},
    {"MTL-ML-DSA-87",          111, ALGO_MTLLIB, ENABLED, 2592, 16, "MTL-ML-DSA-87"},
    {"MTL-SLH-DSA-SHAKE-128s", 113, ALGO_MTLLIB, ENABLED,  128, 16, "MTL-SLH-DSA-SHAKE-128s"},
    {NULL, 0, ALGO_NONE, DISABLED, 0, 0, NULL}};

/**
 * Get the PQC Algorithm properties by name
 * @param keystr Key string
 * @return PQC_DNSSEC_ALGOS Algorithm properties struct
 *                             (or NULL if not present)
 */
PQC_DNSSEC_ALGOS *val_algo_props(char *keystr)
{
    size_t algo_idx = 0;

    // Find the appropriate algorithm
    while (unbound_pqc_val_algos[algo_idx].name != NULL)
    {
        if ((strcmp(unbound_pqc_val_algos[algo_idx].name, (char *)keystr) == 0) && 
            (unbound_pqc_val_algos[algo_idx].enabled == ENABLED))
        {
            return &unbound_pqc_val_algos[algo_idx];
        }
        algo_idx++;
    }
    return NULL;
}

/**
 * Get the PQC Algorithm properties by ID
 * @param algo Algorithm ID
 * @return PQC_DNSSEC_ALGOS Algorithm properties struct
 *                             (or NULL if not present)
 */
PQC_DNSSEC_ALGOS *val_algo_id_props(uint8_t algo)
{
    size_t algo_idx = 0;

    // Find the appropriate algorithm
    while (unbound_pqc_val_algos[algo_idx].name != NULL)
    {
        if ((unbound_pqc_val_algos[algo_idx].number == algo) && 
            (unbound_pqc_val_algos[algo_idx].enabled == ENABLED))
        {
            return &unbound_pqc_val_algos[algo_idx];
        }
        algo_idx++;
    }
    return NULL;
}

/**
 * Get the PQC Algorithm properties by ID
 * @param algo Algorithm ID
 * @return 1 if is MTL algorithm or 0 if not
 */
int val_algo_is_mtl(uint8_t algo)
{
    size_t algo_idx = 0;

    // Find the appropriate algorithm
    while (unbound_pqc_val_algos[algo_idx].name != NULL)
    {
        if ((unbound_pqc_val_algos[algo_idx].number == algo) && 
            (unbound_pqc_val_algos[algo_idx].enabled == ENABLED) &&
            (unbound_pqc_val_algos[algo_idx].library == ALGO_MTLLIB))
        {
            return 1;
        }
        algo_idx++;
    }
    return 0;
}

/**
 * Get the PQC Algorithm hash length value
 * @param algo Algorithm ID
 * @return size of hash in bytes
 */
size_t val_algo_get_hash_size(uint8_t algo) 
{
    PQC_DNSSEC_ALGOS* properties = val_algo_id_props(algo);

    if(properties) 
    {
        return properties->sec_param;
    }
    return 0;
}

/**
 * Get the PQC Algorithm condensed signature header offset
 * @param algo Algorithm ID
 * @return size of the header offset minus the sibiling hash size
 */
size_t val_algo_get_condensed_offset(uint8_t algo)
{
    uint16_t hash_size = val_algo_get_hash_size(algo);

    if (hash_size > 0) 
    {
        return (2 * hash_size) + 2 + hash_size + (MTL_INDEX_LEN * 3);
    }
    return 0;
}



/**
 * MTL Library get the length of the condensed signature from a signature buffer
 * @param buffer     pointer to the signed ladder bytes
 * @param buffer_len length of the signed ladder in bytes
 * @param hash_size  size of the hash for the specific algorithm
 * @return length in bytes of the condensed signature
 */
size_t val_algo_mtl_sig_buffer_condensed_sig_len(uint8_t *buffer, size_t buffer_len,
                                        uint16_t hash_size) {
    size_t buffer_offset = 2 + (3 * (size_t)hash_size) + (MTL_INDEX_LEN * 3);
    uint16_t sib_hash_count = 0;

    if(buffer == NULL || hash_size == 0 || hash_size > 32 ||
       buffer_len < buffer_offset + 2) {
        return 0;
    }
    sib_hash_count = val_algo_read_be16(&buffer[buffer_offset]);
    buffer_offset += 2;
    if(sib_hash_count > 64) {
        return 0;
    }
    if((size_t)sib_hash_count > (buffer_len - buffer_offset) / hash_size) {
        return 0;
    }
    buffer_offset += (size_t)sib_hash_count * hash_size;
    if(buffer_offset > buffer_len)
        return 0;
    return buffer_offset;
}
