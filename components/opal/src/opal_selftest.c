/* Known-answer tests for the crypto backend: the same vectors run on the host and on the chips. */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "opal.h"
#include "opal_crypto.h"

static void unhex(uint8_t *out, const char *h)
{
    for (size_t i = 0; h[2 * i] && h[2 * i + 1]; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static int check(const char *name, int rc, const uint8_t *got, const char *want_hex, size_t n)
{
    uint8_t want[64];
    unhex(want, want_hex);
    int ok = rc == 0 && memcmp(got, want, n) == 0;
    printf("  %-34s %s\n", name, ok ? "ok" : "FAIL");
    return ok ? 0 : 1;
}

int opal_selftest(void)
{
    int fail = 0;
    uint8_t a[32], b[32], o1[64], o2[64];
    if (oc_init()) return 99;

    /* RFC 7748 section 5.2, first vector */
    unhex(a, "a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4");
    unhex(b, "e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c");
    fail += check("X25519 (RFC 7748 5.2)", oc_x25519(o1, a, b), o1,
                  "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552", 32);

    /* RFC 7748 section 6.1: public keys and shared secret, both directions */
    unhex(a, "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    unhex(b, "5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    fail += check("X25519 public A (RFC 7748 6.1)", oc_x25519_public(o1, a), o1,
                  "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", 32);
    fail += check("X25519 public B (RFC 7748 6.1)", oc_x25519_public(o2, b), o2,
                  "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f", 32);
    uint8_t s1[32], s2[32];
    int r = oc_x25519(s1, a, o2) | oc_x25519(s2, b, o1);
    fail += check("X25519 shared A->B", r, s1, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", 32);
    fail += check("X25519 shared B->A", r, s2, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", 32);

    /* RFC 4231 test case 2 */
    const char *msg = "what do ya want for nothing?";
    fail += check("HMAC-SHA256 (RFC 4231 #2)", oc_hmac_sha256(o1, (const uint8_t *)"Jefe", 4, (const uint8_t *)msg,
                                                              strlen(msg)),
                  o1, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", 32);

    /* SHA-256("abc") */
    fail += check("SHA-256 (FIPS 180 abc)", oc_sha256(o1, (const uint8_t *)"abc", 3), o1,
                  "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 32);

    /* RFC 3610 packet vector #1: AES-128-CCM, M = 8, 13-byte nonce, 8-byte header */
    uint8_t key[16], nonce[13], aad[8], pt[23], ct[31], back[23];
    unhex(key, "c0c1c2c3c4c5c6c7c8c9cacbcccdcecf");
    unhex(nonce, "00000003020100a0a1a2a3a4a5");
    unhex(aad, "0001020304050607");
    unhex(pt, "08090a0b0c0d0e0f101112131415161718191a1b1c1d1e");
    fail += check("AES-CCM encrypt (RFC 3610 #1)", oc_ccm_encrypt(key, nonce, aad, 8, pt, 23, ct), ct,
                  "588c979a61c663d2f066d0c2c0f989806d5f6b61dac38417e8d12cfdf926e0", 31);
    fail += check("AES-CCM decrypt (RFC 3610 #1)", oc_ccm_decrypt(key, nonce, aad, 8, ct, 31, back), back,
                  "08090a0b0c0d0e0f101112131415161718191a1b1c1d1e", 23);
    ct[30] ^= 1;
    int rej = oc_ccm_decrypt(key, nonce, aad, 8, ct, 31, back) != 0;
    printf("  %-34s %s\n", "AES-CCM rejects a forged tag", rej ? "ok" : "FAIL");
    fail += !rej;
    /* speed of the operation every new link costs */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 4; i++) oc_x25519(s1, a, o2);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / 4;
    printf("  X25519 takes %.1f ms on this CPU\n", ms);
    return fail;
}
