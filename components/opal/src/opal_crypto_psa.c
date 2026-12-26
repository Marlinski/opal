#include <string.h>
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

#ifdef ESP_PLATFORM
/* AES-CCM (RFC 3610, M = 8, L = 2) on the AES engine's DMA modes: the CBC-MAC and the CTR pass each run
 * as one burst. Driving the engine one block at a time, as the generic code does, costs about 1.1 ms
 * for a 1440-byte frame on an ESP32-S3; this takes a small fraction of that. The core calls the crypto
 * under its lock, so the static buffers are not shared between tasks. */
#include "aes/esp_aes.h"

#define CCM_MAX (16 + 16 + 64 + 1504) /* B0, encoded AAD (at most 62 bytes here), padded payload */
static uint8_t mac_in[CCM_MAX], mac_out[CCM_MAX];

static int cbc_mac(esp_aes_context *c, const uint8_t nonce[13], const uint8_t *aad, size_t alen, const uint8_t *pt,
                   size_t len, uint8_t tag[16])
{
    if (alen > 62) return -1;
    size_t n = 0;
    mac_in[n++] = (alen ? 0x40 : 0) | ((8 - 2) / 2) << 3 | (2 - 1);
    memcpy(mac_in + n, nonce, 13);
    n += 13;
    mac_in[n++] = (uint8_t)(len >> 8);
    mac_in[n++] = (uint8_t)len;
    if (alen) {
        mac_in[n++] = 0;
        mac_in[n++] = (uint8_t)alen;
        memcpy(mac_in + n, aad, alen);
        n += alen;
        while (n % 16) mac_in[n++] = 0;
    }
    if (n + len + 16 > CCM_MAX) return -1;
    memcpy(mac_in + n, pt, len);
    n += len;
    while (n % 16) mac_in[n++] = 0;
    uint8_t iv[16] = {0};
    if (esp_aes_crypt_cbc(c, ESP_AES_ENCRYPT, n, iv, mac_in, mac_out)) return -1;
    memcpy(tag, mac_out + n - 16, 16);
    return 0;
}

static int ctr(esp_aes_context *c, const uint8_t nonce[13], const uint8_t *in, size_t len, uint8_t *out, uint8_t s0[16])
{
    uint8_t a[16] = {2 - 1}, stream[16];
    memcpy(a + 1, nonce, 13); /* counter 0: encrypts the tag */
    if (esp_aes_crypt_ecb(c, ESP_AES_ENCRYPT, a, s0)) return -1;
    a[15] = 1;
    size_t off = 0;
    return len ? esp_aes_crypt_ctr(c, len, &off, a, stream, in, out) : 0;
}

int oc_ccm_encrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                   const uint8_t *pt, size_t len, uint8_t *ct)
{
    esp_aes_context c;
    esp_aes_init(&c);
    uint8_t t[16], s0[16];
    int r = esp_aes_setkey(&c, key, 128) || cbc_mac(&c, nonce, aad, alen, pt, len, t) || ctr(&c, nonce, pt, len, ct, s0);
    esp_aes_free(&c);
    if (r) return -1;
    for (int i = 0; i < 8; i++) ct[len + i] = t[i] ^ s0[i];
    return 0;
}

int oc_ccm_decrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                   const uint8_t *ct, size_t len, uint8_t *pt)
{
    if (len < 8) return -1;
    len -= 8;
    esp_aes_context c;
    esp_aes_init(&c);
    uint8_t t[16], s0[16];
    int r = esp_aes_setkey(&c, key, 128) || ctr(&c, nonce, ct, len, pt, s0) || cbc_mac(&c, nonce, aad, alen, pt, len, t);
    esp_aes_free(&c);
    if (r) return -1;
    uint8_t d = 0;
    for (int i = 0; i < 8; i++) d |= (uint8_t)(t[i] ^ s0[i] ^ ct[len + i]); /* constant time */
    if (d) {
        memset(pt, 0, len);
        return -1;
    }
    return 0;
}
#define oc_ccm_encrypt oc_ccm_encrypt_psa /* the generic version stays, for the self-test */
#define oc_ccm_decrypt oc_ccm_decrypt_psa
#endif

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
