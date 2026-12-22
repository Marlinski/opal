/* OpenSSL backend, used by the host simulator and tests. */
#include "opal_crypto.h"

#include <openssl/evp.h>

int oc_init(void)
{
    return 0;
}

int oc_x25519_public(uint8_t pub[32], const uint8_t priv[32])
{
    EVP_PKEY *k = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv, 32);
    if (!k) return -1;
    size_t n = 32;
    int ok = EVP_PKEY_get_raw_public_key(k, pub, &n) == 1 && n == 32;
    EVP_PKEY_free(k);
    return ok ? 0 : -1;
}

int oc_x25519(uint8_t shared[32], const uint8_t priv[32], const uint8_t peer[32])
{
    int ok = 0;
    EVP_PKEY *k = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv, 32);
    EVP_PKEY *p = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, peer, 32);
    EVP_PKEY_CTX *c = k ? EVP_PKEY_CTX_new(k, NULL) : NULL;
    size_t n = 32;
    if (c && p && EVP_PKEY_derive_init(c) == 1 && EVP_PKEY_derive_set_peer(c, p) == 1 &&
        EVP_PKEY_derive(c, shared, &n) == 1 && n == 32)
        ok = 1;
    EVP_PKEY_CTX_free(c);
    EVP_PKEY_free(p);
    EVP_PKEY_free(k);
    return ok ? 0 : -1;
}

int oc_sha256(uint8_t out[32], const uint8_t *msg, size_t len)
{
    unsigned n = 0;
    return (EVP_Digest(msg, len, out, &n, EVP_sha256(), NULL) == 1 && n == 32) ? 0 : -1;
}

int oc_hmac_sha256(uint8_t out[32], const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen)
{
    size_t n = 0;
    return EVP_Q_mac(NULL, "HMAC", NULL, "SHA256", NULL, key, klen, msg, mlen, out, 32, &n) && n == 32 ? 0 : -1;
}

int oc_ccm_encrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                   const uint8_t *pt, size_t len, uint8_t *ct)
{
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int l, ok = c && EVP_EncryptInit_ex(c, EVP_aes_128_ccm(), NULL, NULL, NULL) == 1 &&
                EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_IVLEN, 13, NULL) == 1 &&
                EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, 8, NULL) == 1 &&
                EVP_EncryptInit_ex(c, NULL, NULL, key, nonce) == 1 &&
                EVP_EncryptUpdate(c, NULL, &l, NULL, (int)len) == 1 &&
                (alen == 0 || EVP_EncryptUpdate(c, NULL, &l, aad, (int)alen) == 1) &&
                EVP_EncryptUpdate(c, ct, &l, pt, (int)len) == 1 && EVP_EncryptFinal_ex(c, ct + l, &l) == 1 &&
                EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_GET_TAG, 8, ct + len) == 1;
    EVP_CIPHER_CTX_free(c);
    return ok ? 0 : -1;
}

int oc_ccm_decrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                   const uint8_t *ct, size_t len, uint8_t *pt)
{
    if (len < 8) return -1;
    size_t m = len - 8;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int l, ok = c && EVP_DecryptInit_ex(c, EVP_aes_128_ccm(), NULL, NULL, NULL) == 1 &&
                EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_IVLEN, 13, NULL) == 1 &&
                EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, 8, (void *)(ct + m)) == 1 &&
                EVP_DecryptInit_ex(c, NULL, NULL, key, nonce) == 1 &&
                EVP_DecryptUpdate(c, NULL, &l, NULL, (int)m) == 1 &&
                (alen == 0 || EVP_DecryptUpdate(c, NULL, &l, aad, (int)alen) == 1) &&
                EVP_DecryptUpdate(c, pt, &l, ct, (int)m) > 0;
    EVP_CIPHER_CTX_free(c);
    return ok ? 0 : -1;
}
