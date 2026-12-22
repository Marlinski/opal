/* PSA Crypto backend (ESP-IDF 6, mbedTLS 4 / TF-PSA-Crypto). AES and SHA use the chip's accelerators. */
#include "opal_crypto.h"

#include <psa/crypto.h>

int oc_init(void)
{
    return psa_crypto_init() == PSA_SUCCESS ? 0 : -1;
}

static int import_x25519(const uint8_t priv[32], psa_key_id_t *id)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_bits(&a, 255);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&a, PSA_ALG_ECDH);
    return psa_import_key(&a, priv, 32, id) == PSA_SUCCESS ? 0 : -1;
}

int oc_x25519_public(uint8_t pub[32], const uint8_t priv[32])
{
    psa_key_id_t id;
    if (import_x25519(priv, &id)) return -1;
    size_t n = 0;
    psa_status_t st = psa_export_public_key(id, pub, 32, &n);
    psa_destroy_key(id);
    return (st == PSA_SUCCESS && n == 32) ? 0 : -1;
}

int oc_x25519(uint8_t shared[32], const uint8_t priv[32], const uint8_t peer[32])
{
    psa_key_id_t id;
    if (import_x25519(priv, &id)) return -1;
    size_t n = 0;
    psa_status_t st = psa_raw_key_agreement(PSA_ALG_ECDH, id, peer, 32, shared, 32, &n);
    psa_destroy_key(id);
    return (st == PSA_SUCCESS && n == 32) ? 0 : -1;
}

int oc_sha256(uint8_t out[32], const uint8_t *msg, size_t len)
{
    size_t n = 0;
    return (psa_hash_compute(PSA_ALG_SHA_256, msg, len, out, 32, &n) == PSA_SUCCESS && n == 32) ? 0 : -1;
}

int oc_hmac_sha256(uint8_t out[32], const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&a, klen * 8);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id;
    if (psa_import_key(&a, key, klen, &id) != PSA_SUCCESS) return -1;
    size_t n = 0;
    psa_status_t st = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256), msg, mlen, out, 32, &n);
    psa_destroy_key(id);
    return (st == PSA_SUCCESS && n == 32) ? 0 : -1;
}

#define CCM8 PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, 8)

static int import_aes(const uint8_t key[16], psa_key_id_t *id)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&a, 128);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&a, CCM8);
    return psa_import_key(&a, key, 16, id) == PSA_SUCCESS ? 0 : -1;
}

int oc_ccm_encrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                   const uint8_t *pt, size_t len, uint8_t *ct)
{
    psa_key_id_t id;
    if (import_aes(key, &id)) return -1;
    size_t n = 0;
    psa_status_t st = psa_aead_encrypt(id, CCM8, nonce, 13, aad, alen, pt, len, ct, len + 8, &n);
    psa_destroy_key(id);
    return (st == PSA_SUCCESS && n == len + 8) ? 0 : -1;
}

int oc_ccm_decrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                   const uint8_t *ct, size_t len, uint8_t *pt)
{
    if (len < 8) return -1;
    psa_key_id_t id;
    if (import_aes(key, &id)) return -1;
    size_t n = 0;
    psa_status_t st = psa_aead_decrypt(id, CCM8, nonce, 13, aad, alen, ct, len, pt, len - 8, &n);
    psa_destroy_key(id);
    return (st == PSA_SUCCESS && n == len - 8) ? 0 : -1;
}
