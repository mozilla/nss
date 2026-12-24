/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef COMPKEM_UTIL_H
#define COMPKEM_UTIL_H

#include "eccutil.h"
#include "kyber.h"

/*
 * Sizes for the PQ/T hybrid KEMs of CKM_COMP_KEM.  Each combines an ML-KEM
 * parameter set with a traditional group, and derives its shared secret as
 *
 *     SHA3-256(ss_PQ || ss_T || ct_T || pk_T || label)
 *
 * where the label is fixed by the parameter set.  Encapsulation keys and
 * ciphertexts are the concatenation of the two component values, post-quantum
 * part first.  A decapsulation key (CKA_VALUE) is the ML-KEM seed (d || z)
 * followed by the traditional private key.
 *
 * A decapsulation key can also be created from a 32-byte seed, as HPKE
 * serializes it.  That seed is expanded with
 *
 *     e = SHAKE256(seed, KYBER_KEYPAIR_COIN_BYTES + Nseed_T)
 *
 * taking the ML-KEM (d, z) from the first KYBER_KEYPAIR_COIN_BYTES and
 * deriving the group scalar from the remainder.
 */

/* Every existing variant uses a SHA3-256 shared secret. */
#define COMP_KEM_SEED_BYTES 32U
#define COMP_KEM_SHARED_SECRET_BYTES 32U

typedef enum {
    params_comp_kem_invalid,

    /* CKP_COMP_KEM_MLKEM768_X25519 */
    params_comp_kem_mlkem768_x25519,
} CompKemParams;

/* MLKEM768-X25519 a.k.a. X-Wing */
#define MLKEM768X25519_PUBLIC_KEY_BYTES \
    (KYBER768_PUBLIC_KEY_BYTES + X25519_PUBLIC_KEY_BYTES) /* 1216 */
#define MLKEM768X25519_PRIVATE_KEY_BYTES \
    (KYBER_KEYPAIR_COIN_BYTES + 32U) /* 96 */
#define MLKEM768X25519_CIPHERTEXT_BYTES \
    (KYBER768_CIPHERTEXT_BYTES + X25519_PUBLIC_KEY_BYTES) /* 1120 */

#define MAX_COMP_KEM_PUBLIC_KEY_BYTES MLKEM768X25519_PUBLIC_KEY_BYTES
#define MAX_COMP_KEM_CIPHERTEXT_BYTES MLKEM768X25519_CIPHERTEXT_BYTES

#define MLKEM768X25519_EXPANDED_SEED_BYTES (KYBER_KEYPAIR_COIN_BYTES + 32U) /* 96 */

#define MAX_COMP_KEM_EXPANDED_SEED_BYTES MLKEM768X25519_EXPANDED_SEED_BYTES

#endif /* COMPKEM_UTIL_H */
