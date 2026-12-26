/* Crypto primitives used by the core. Two backends: PSA (ESP-IDF, mbedTLS 4) and OpenSSL (host). */
#pragma once

#include <stddef.h>
#include <stdint.h>

int oc_init(void);
int oc_x25519_public(uint8_t pub[32], const uint8_t priv[32]);
int oc_x25519(uint8_t shared[32], const uint8_t priv[32], const uint8_t peer[32]);
int oc_sha256(uint8_t out[32], const uint8_t *msg, size_t len);
int oc_hmac_sha256(uint8_t out[32], const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen);
/* AES-128-CCM, 13-byte nonce, 8-byte tag appended to the ciphertext. */
int oc_ccm_encrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                   const uint8_t *pt, size_t len, uint8_t *ct_and_tag);
/* len includes the tag. Returns 0 only if the tag verifies. */
int oc_ccm_decrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                   const uint8_t *ct_and_tag, size_t len, uint8_t *pt);

#ifdef ESP_PLATFORM /* the generic PSA versions, kept to check the fast ones */
int oc_ccm_encrypt_psa(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                       const uint8_t *pt, size_t len, uint8_t *ct);
int oc_ccm_decrypt_psa(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                       const uint8_t *ct, size_t len, uint8_t *pt);
#endif
