/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "blapi.h"
#include "compkem.h"
#include "kem.h"
#include "pkcs11i.h"
#include "pkcs11n.h"
#include "secerr.h"
#include "secitem.h"
#include "secport.h"
#include "softoken.h"

/* change to the largest KEM Secret Bytes value supported */
#define MAX_SHARED_SECRET_BYTES KYBER_SHARED_SECRET_BYTES

CK_ML_KEM_PARAMETER_SET_TYPE
sftk_kyber_InternalToPK11Param(KyberParams params)
{
    switch (params) {
        case params_ml_kem512:
        case params_ml_kem512_test_mode:
            return CKP_ML_KEM_512;
        case params_ml_kem768:
        case params_ml_kem768_test_mode:
            return CKP_ML_KEM_768;
        case params_ml_kem1024:
        case params_ml_kem1024_test_mode:
            return CKP_ML_KEM_1024;
        default:
            return CKP_INVALID_ID;
    }
}
KyberParams
sftk_kyber_PK11ParamToInternal(CK_ML_KEM_PARAMETER_SET_TYPE pk11ParamSet)
{
    switch (pk11ParamSet) {
        case CKP_ML_KEM_512:
            return params_ml_kem512;
        case CKP_NSS_ML_KEM_768:
        case CKP_ML_KEM_768:
            return params_ml_kem768;
        case CKP_ML_KEM_1024:
            return params_ml_kem1024;
        default:
            return params_kyber_invalid;
    }
}

size_t
sftk_kyber_pubKeyLen(KyberParams params)
{
    switch (params) {
        case params_ml_kem512:
        case params_ml_kem512_test_mode:
            return MLKEM512_PUBLIC_KEY_BYTES;
        case params_ml_kem768:
        case params_ml_kem768_test_mode:
            return KYBER768_PUBLIC_KEY_BYTES;
        case params_ml_kem1024:
        case params_ml_kem1024_test_mode:
            return MLKEM1024_PUBLIC_KEY_BYTES;
        default:
            return 0;
    }
}

SECItem *
sftk_kyber_AllocPubKeyItem(KyberParams params, SECItem *pubkey)
{
    size_t pubKeyLen = sftk_kyber_pubKeyLen(params);
    if (pubKeyLen == 0) {
        return NULL;
    }
    return SECITEM_AllocItem(NULL, pubkey, (int)pubKeyLen);
}

SECItem *
sftk_kyber_AllocPrivKeyItem(KyberParams params, SECItem *privkey)
{
    switch (params) {
        case params_ml_kem512:
        case params_ml_kem512_test_mode:
            return SECITEM_AllocItem(NULL, privkey, MLKEM512_PRIVATE_KEY_BYTES);
        case params_ml_kem768:
        case params_ml_kem768_test_mode:
            return SECITEM_AllocItem(NULL, privkey, KYBER768_PRIVATE_KEY_BYTES);
        case params_ml_kem1024:
        case params_ml_kem1024_test_mode:
            return SECITEM_AllocItem(NULL, privkey, MLKEM1024_PRIVATE_KEY_BYTES);
        default:
            return NULL;
    }
}

/*
 * The concrete PQ/T hybrid KEMs of draft-irtf-cfrg-concrete-hybrid-kems.
 *
 * Each composes an ML-KEM parameter set with a nominal group.  A decapsulation
 * key is the ML-KEM seed (d || z) followed by the group private key.
 * Encapsulation keys and ciphertexts are the concatenation of the two
 * components, post-quantum part first, and the shared secret is
 *
 *     SHA3-256(ss_PQ || ss_T || ct_T || ek_T || label)
 *
 * Note that the label is appended, not prepended.  Each parameter set has its
 * own label.
 *
 * Only MLKEM768-X25519 is implemented.  A private key can also be created from
 * a 32-byte seed that both component private keys are expanded from with
 * SHAKE256; see sftk_comp_kem_SeedToValue.
 */

/* Combiner label for CKP_COMP_KEM_MLKEM768_X25519: "\.//^\" */
static const unsigned char sftk_mlkem768x25519_label[] = {
    0x5c, 0x2e, 0x2f, 0x2f, 0x5e, 0x5c
};

/* DER-encoded OID 1.3.101.110 (id-X25519).  Hybrid key objects carry no
 * CKA_EC_PARAMS, so the group is implied by the parameter set and decoded
 * from here when ECDH_Derive needs it. */
static const unsigned char sftk_x25519_curve_oid[] = {
    0x06, 0x03, 0x2b, 0x65, 0x6e
};

typedef struct sftkCompKemParamsStr {
    CK_COMP_KEM_PARAMETER_SET_TYPE paramSet;
    KyberParams pqParams;
    const unsigned char *curveOid; /* DER encoded, for EC_DecodeParams */
    unsigned int curveOidLen;
    const unsigned char *label;
    unsigned int labelLen;
    unsigned int tSeedLen;   /* Nseed_T: the group's share of the expansion */
    unsigned int tScalarLen; /* Nscalar */
    unsigned int tElemLen;   /* Nelem: wire size of pk_T and ct_T */
    unsigned int pubKeyLen;  /* Nek */
    unsigned int privKeyLen; /* Ndk: ML-KEM seed plus sk_T */
    unsigned int cipherLen;  /* Nct */
} sftkCompKemParams;

static const sftkCompKemParams sftk_compKemParams[] = {
    { CKP_COMP_KEM_MLKEM768_X25519, params_ml_kem768,
      sftk_x25519_curve_oid, sizeof(sftk_x25519_curve_oid),
      sftk_mlkem768x25519_label, sizeof(sftk_mlkem768x25519_label),
      32, 32, X25519_PUBLIC_KEY_BYTES,
      MLKEM768X25519_PUBLIC_KEY_BYTES, MLKEM768X25519_PRIVATE_KEY_BYTES,
      MLKEM768X25519_CIPHERTEXT_BYTES },
};

/* Largest values across the whole family, for stack buffers. */
#define MAX_COMP_KEM_GROUP_SEED_BYTES \
    (MAX_COMP_KEM_EXPANDED_SEED_BYTES - KYBER_KEYPAIR_COIN_BYTES) /* 128 */
#define MAX_COMP_KEM_SCALAR_BYTES 48U                             /* P-384 */

static const sftkCompKemParams *
sftk_comp_kem_GetParams(CK_ULONG paramSet)
{
    for (unsigned int i = 0; i < PR_ARRAY_SIZE(sftk_compKemParams); i++) {
        if (sftk_compKemParams[i].paramSet == paramSet) {
            return &sftk_compKemParams[i];
        }
    }
    return NULL;
}

CK_COMP_KEM_PARAMETER_SET_TYPE
sftk_comp_kem_InternalToPK11Param(CompKemParams params)
{
    switch (params) {
        case params_comp_kem_mlkem768_x25519:
            return CKP_COMP_KEM_MLKEM768_X25519;
        default:
            return CKP_INVALID_ID;
    }
}

unsigned int
sftk_comp_kem_PubKeyLen(CK_COMP_KEM_PARAMETER_SET_TYPE paramSet)
{
    const sftkCompKemParams *params = sftk_comp_kem_GetParams(paramSet);
    return params ? params->pubKeyLen : 0;
}

unsigned int
sftk_comp_kem_PrivKeyLen(CK_COMP_KEM_PARAMETER_SET_TYPE paramSet)
{
    const sftkCompKemParams *params = sftk_comp_kem_GetParams(paramSet);
    return params ? params->privKeyLen : 0;
}

/*
 * Allocate *ecParams and populate it based on the selected hybrid KEM.
 * On success, this allocates an arena under `(*ecParams)->arena`
 * that the caller is then responsible for.
 */
static CK_RV
sftk_comp_kem_DecodeCurve(const sftkCompKemParams *params, ECParams **ecParams)
{
    SECItem encoded = { siBuffer, (unsigned char *)params->curveOid,
                        params->curveOidLen };

    if (EC_DecodeParams(&encoded, ecParams) != SECSuccess) {
        return sftk_MapCryptError(PORT_GetError());
    }
    return CKR_OK;
}

/*
 * RandomScalar for the nominal group.  For Curve25519 this is the identity
 * (draft-irtf-cfrg-concrete-hybrid-kems section 3.1.2), so Nseed_T equals
 * Nscalar.  P-256 uses rejection sampling over two Nscalar-sized draws,
 * which is why its Nseed_T is larger than Nscalar.
 */
static CK_RV
sftk_comp_kem_RandomScalar(const sftkCompKemParams *params,
                           const unsigned char *seed, SECItem *scalar)
{
    switch (params->paramSet) {
        case CKP_COMP_KEM_MLKEM768_X25519:
            PORT_Memcpy(scalar->data, seed, params->tScalarLen);
            scalar->len = params->tScalarLen;
            return CKR_OK;
        default:
            return CKR_PARAMETER_SET_NOT_SUPPORTED;
    }
}

/*
 * Turn Nseed_PQ + Nseed_T bytes of uniform randomness into a decapsulation key:
 *
 *     dk = e[0:Nseed_PQ] || RandomScalar(e[Nseed_PQ:])
 *
 * value must have room for params->privKeyLen bytes.
 */
static CK_RV
sftk_comp_kem_RandomToValue(const sftkCompKemParams *params,
                            const unsigned char *random, SECItem *value)
{
    PORT_Assert(value->len >= params->privKeyLen);
    PORT_Assert(params->privKeyLen ==
                KYBER_KEYPAIR_COIN_BYTES + params->tScalarLen);

    SECItem scalar = { siBuffer, &value->data[KYBER_KEYPAIR_COIN_BYTES],
                       params->tScalarLen };
    PORT_Memcpy(value->data, random, KYBER_KEYPAIR_COIN_BYTES);
    CK_RV crv = sftk_comp_kem_RandomScalar(params,
                                           &random[KYBER_KEYPAIR_COIN_BYTES],
                                           &scalar);
    if (crv != CKR_OK) {
        return crv;
    }
    value->len = params->privKeyLen;
    return CKR_OK;
}

/*
 * Expand a decapsulation key into both component key pairs:
 *
 *     (dk_PQ, ek_PQ) = ML-KEM.KeyGen_internal(dk[0:Nseed_PQ])
 *     sk_T = dk[Nseed_PQ:]; pk_T = Exp(g, sk_T)
 *
 * All four output items are allocated here on success and must be freed by
 * the caller with SECITEM_ZfreeItem; on failure none are left allocated.
 */
static CK_RV
sftk_comp_kem_ExpandValue(const sftkCompKemParams *params, const SECItem *value,
                          ECParams *ecParams, SECItem *pqPriv, SECItem *pqPub,
                          SECItem *tPriv, SECItem *tPub)
{
    CK_RV crv = CKR_HOST_MEMORY;
    SECStatus rv;

    PORT_Memset(pqPriv, 0, sizeof(*pqPriv));
    PORT_Memset(pqPub, 0, sizeof(*pqPub));
    PORT_Memset(tPriv, 0, sizeof(*tPriv));
    PORT_Memset(tPub, 0, sizeof(*tPub));

    if (value->len != params->privKeyLen) {
        return CKR_ATTRIBUTE_VALUE_INVALID;
    }

    SECItem pqSeed = { siBuffer, value->data, KYBER_KEYPAIR_COIN_BYTES };
    if (!sftk_kyber_AllocPrivKeyItem(params->pqParams, pqPriv) ||
        !sftk_kyber_AllocPubKeyItem(params->pqParams, pqPub) ||
        !SECITEM_AllocItem(NULL, tPriv, params->tScalarLen) ||
        !SECITEM_AllocItem(NULL, tPub, params->tElemLen)) {
        goto loser;
    }

    rv = Kyber_NewKey(params->pqParams, &pqSeed, pqPriv, pqPub);
    if (rv != SECSuccess) {
        crv = sftk_MapCryptError(PORT_GetError());
        goto loser;
    }

    PORT_Memcpy(tPriv->data, &value->data[KYBER_KEYPAIR_COIN_BYTES],
                params->tScalarLen);
    rv = EC_DerivePublicKey(tPriv, ecParams, tPub);
    if (rv != SECSuccess) {
        crv = sftk_MapCryptError(PORT_GetError());
        goto loser;
    }

    return CKR_OK;

loser:
    SECITEM_ZfreeItem(pqPriv, PR_FALSE);
    SECITEM_ZfreeItem(pqPub, PR_FALSE);
    SECITEM_ZfreeItem(tPriv, PR_FALSE);
    SECITEM_ZfreeItem(tPub, PR_FALSE);
    return crv;
}

/*
 * ss = SHA3-256(ss_PQ || ss_T || ct_T || pk_T || label)
 *
 * The inputs are absorbed directly rather than assembled into a contiguous
 * buffer: the two shared secrets would otherwise be copied into a second
 * location that has to be scrubbed, and the buffer would need a bound that
 * every future parameter set has to be checked against.
 */
static CK_RV
sftk_comp_kem_Combine(const sftkCompKemParams *params, const SECItem *pqSecret,
                      const SECItem *tSecret, const SECItem *tCipher,
                      const SECItem *tPub, SECItem *secret)
{
    SHA3_256Context *ctx = NULL;
    unsigned int digestLen = 0;

    if (secret->len < COMP_KEM_SHARED_SECRET_BYTES) {
        return CKR_FUNCTION_FAILED;
    }

    ctx = SHA3_256_NewContext();
    if (ctx == NULL) {
        return CKR_HOST_MEMORY;
    }
    SHA3_256_Begin(ctx);
    SHA3_256_Update(ctx, pqSecret->data, pqSecret->len);
    SHA3_256_Update(ctx, tSecret->data, tSecret->len);
    SHA3_256_Update(ctx, tCipher->data, tCipher->len);
    SHA3_256_Update(ctx, tPub->data, tPub->len);
    SHA3_256_Update(ctx, params->label, params->labelLen);
    SHA3_256_End(ctx, secret->data, &digestLen,
                 COMP_KEM_SHARED_SECRET_BYTES);
    /* Resets the Keccak state before freeing it. */
    SHA3_256_DestroyContext(ctx, PR_TRUE);

    if (digestLen != COMP_KEM_SHARED_SECRET_BYTES) {
        return CKR_FUNCTION_FAILED;
    }
    secret->len = COMP_KEM_SHARED_SECRET_BYTES;
    return CKR_OK;
}

/* Expand a seed into a decapsulation key:
 *
 *     e = SHAKE256(seed, Nseed_PQ + Nseed_T)
 *
 * then as sftk_comp_kem_RandomToValue.  value is allocated here. */
CK_RV
sftk_comp_kem_SeedToValue(CK_COMP_KEM_PARAMETER_SET_TYPE paramSet,
                          const SECItem *seed, SECItem *value)
{
    const sftkCompKemParams *params = sftk_comp_kem_GetParams(paramSet);
    unsigned char expanded[MAX_COMP_KEM_EXPANDED_SEED_BYTES];
    CK_RV crv;

    PORT_Memset(value, 0, sizeof(*value));
    if (params == NULL) {
        return CKR_PARAMETER_SET_NOT_SUPPORTED;
    }
    if (seed->len != COMP_KEM_SEED_BYTES) {
        return CKR_ATTRIBUTE_VALUE_INVALID;
    }

    unsigned int expandedLen = KYBER_KEYPAIR_COIN_BYTES + params->tSeedLen;
    PORT_Assert(expandedLen <= sizeof(expanded));
    if (SHAKE_256_HashBuf(expanded, expandedLen, seed->data, seed->len) !=
        SECSuccess) {
        return sftk_MapCryptError(PORT_GetError());
    }
    if (!SECITEM_AllocItem(NULL, value, params->privKeyLen)) {
        crv = CKR_HOST_MEMORY;
    } else {
        crv = sftk_comp_kem_RandomToValue(params, expanded, value);
        if (crv != CKR_OK) {
            SECITEM_ZfreeItem(value, PR_FALSE);
        }
    }
    PORT_SafeZero(expanded, sizeof(expanded));
    return crv;
}

/* Derive the serialized encapsulation key from a decapsulation key.
 * pubKey is allocated here. */
CK_RV
sftk_comp_kem_PubKeyFromValue(CK_COMP_KEM_PARAMETER_SET_TYPE paramSet,
                              const SECItem *value, SECItem *pubKey)
{
    const sftkCompKemParams *params = sftk_comp_kem_GetParams(paramSet);
    ECParams *ecParams = NULL;
    SECItem pqPriv, pqPub, tPriv, tPub;
    CK_RV crv;

    if (params == NULL) {
        return CKR_PARAMETER_SET_NOT_SUPPORTED;
    }
    crv = sftk_comp_kem_DecodeCurve(params, &ecParams);
    if (crv != CKR_OK) {
        return crv;
    }
    crv = sftk_comp_kem_ExpandValue(params, value, ecParams, &pqPriv, &pqPub,
                                    &tPriv, &tPub);
    if (crv != CKR_OK) {
        PORT_FreeArena(ecParams->arena, PR_TRUE);
        return crv;
    }

    PORT_Memset(pubKey, 0, sizeof(*pubKey));
    if (!SECITEM_AllocItem(NULL, pubKey, params->pubKeyLen)) {
        crv = CKR_HOST_MEMORY;
        goto cleanup;
    }
    PORT_Assert(pqPub.len + tPub.len == params->pubKeyLen);
    PORT_Memcpy(pubKey->data, pqPub.data, pqPub.len);
    PORT_Memcpy(&pubKey->data[pqPub.len], tPub.data, tPub.len);

cleanup:
    PORT_FreeArena(ecParams->arena, PR_TRUE);
    SECITEM_ZfreeItem(&pqPriv, PR_FALSE);
    SECITEM_ZfreeItem(&pqPub, PR_FALSE);
    SECITEM_ZfreeItem(&tPriv, PR_FALSE);
    SECITEM_ZfreeItem(&tPub, PR_FALSE);
    return crv;
}

/* Fill in publicKey from the decapsulation key and parameter set held by
 * privateKey. */
CK_RV
sftk_comp_kem_PutPubKey(SFTKObject *publicKey, SFTKObject *privateKey)
{
    CK_OBJECT_CLASS classType = CKO_PUBLIC_KEY;
    CK_KEY_TYPE keyType = CKK_COMP_KEM;
    CK_BBOOL cktrue = CK_TRUE;
    CK_ULONG paramSet;
    SECItem pubKey = { siBuffer, NULL, 0 };
    SFTKAttribute *valueAttr;
    CK_RV crv;

    crv = sftk_GetULongAttribute(privateKey, CKA_PARAMETER_SET, &paramSet);
    if (crv != CKR_OK) {
        return CKR_TEMPLATE_INCOMPLETE;
    }
    valueAttr = sftk_FindAttribute(privateKey, CKA_VALUE);
    if (valueAttr == NULL) {
        return CKR_TEMPLATE_INCOMPLETE;
    }
    SECItem value = { siBuffer, valueAttr->attrib.pValue,
                      (unsigned int)valueAttr->attrib.ulValueLen };
    crv = sftk_comp_kem_PubKeyFromValue(paramSet, &value, &pubKey);
    sftk_FreeAttribute(valueAttr);
    if (crv != CKR_OK) {
        return crv;
    }

    crv = sftk_forceAttribute(publicKey, CKA_VALUE, sftk_item_expand(&pubKey));
    SECITEM_ZfreeItem(&pubKey, PR_FALSE);
    if (crv != CKR_OK) {
        return crv;
    }
    crv = sftk_forceAttribute(publicKey, CKA_PARAMETER_SET, &paramSet,
                              sizeof(paramSet));
    if (crv != CKR_OK) {
        return crv;
    }
    crv = sftk_forceAttribute(publicKey, CKA_CLASS, &classType,
                              sizeof(classType));
    if (crv != CKR_OK) {
        return crv;
    }
    crv = sftk_forceAttribute(publicKey, CKA_KEY_TYPE, &keyType,
                              sizeof(keyType));
    if (crv != CKR_OK) {
        return crv;
    }
    if (sftk_isTrue(privateKey, CKA_DECAPSULATE)) {
        crv = sftk_forceAttribute(publicKey, CKA_ENCAPSULATE, &cktrue,
                                  sizeof(cktrue));
    }
    return crv;
}

/*
 * Encaps(ek):
 *     (ss_PQ, ct_PQ) = ML-KEM.Encaps(ek_PQ)
 *     ek_T = RandomScalar(random(Nseed_T))
 *     ct_T = Exp(g, ek_T); ss_T = ElementToSharedSecret(Exp(pk_T, ek_T))
 *
 * ciphertext is written in place and must already be cipherLen bytes.
 */
static CK_RV
sftk_comp_kem_Encapsulate(const sftkCompKemParams *params,
                          const SECItem *pubKey, SECItem *ciphertext,
                          SECItem *secret)
{
    unsigned int pqPubLen = (unsigned int)sftk_kyber_pubKeyLen(params->pqParams);
    unsigned int pqCipherLen = params->cipherLen - params->tElemLen;
    ECParams *ecParams = NULL;
    unsigned char ephemeralSeed[MAX_COMP_KEM_GROUP_SEED_BYTES];
    unsigned char ephemeralBuf[MAX_COMP_KEM_SCALAR_BYTES];
    unsigned char pqSecretBuf[KYBER_SHARED_SECRET_BYTES];
    SECItem ephemeral = { siBuffer, ephemeralBuf, params->tScalarLen };
    SECItem pqSecret = { siBuffer, pqSecretBuf, sizeof(pqSecretBuf) };
    SECItem tSecret = { siBuffer, NULL, 0 }; /* ECDH_Derive allocates */
    CK_RV crv;
    SECStatus rv;

    PORT_Assert(params->tSeedLen <= sizeof(ephemeralSeed));
    PORT_Assert(params->tScalarLen <= sizeof(ephemeralBuf));
    if (pubKey->len != params->pubKeyLen ||
        ciphertext->len != params->cipherLen) {
        return CKR_ARGUMENTS_BAD;
    }

    SECItem pqPub = { siBuffer, pubKey->data, pqPubLen };
    SECItem tPub = { siBuffer, &pubKey->data[pqPubLen], params->tElemLen };
    SECItem pqCipher = { siBuffer, ciphertext->data, pqCipherLen };
    SECItem tCipher = { siBuffer, &ciphertext->data[pqCipherLen],
                        params->tElemLen };

    crv = sftk_comp_kem_DecodeCurve(params, &ecParams);
    if (crv != CKR_OK) {
        return crv;
    }

    rv = RNG_GenerateGlobalRandomBytes(ephemeralSeed, params->tSeedLen);
    if (rv != SECSuccess) {
        crv = sftk_MapCryptError(PORT_GetError());
        goto cleanup;
    }
    crv = sftk_comp_kem_RandomScalar(params, ephemeralSeed, &ephemeral);
    if (crv != CKR_OK) {
        goto cleanup;
    }

    rv = EC_DerivePublicKey(&ephemeral, ecParams, &tCipher);
    if (rv != SECSuccess) {
        crv = sftk_MapCryptError(PORT_GetError());
        goto cleanup;
    }
    rv = ECDH_Derive(&tPub, ecParams, &ephemeral, PR_FALSE, &tSecret);
    if (rv != SECSuccess) {
        crv = sftk_MapCryptError(PORT_GetError());
        goto cleanup;
    }

    rv = Kyber_Encapsulate(params->pqParams, /* seed */ NULL, &pqPub,
                           &pqCipher, &pqSecret);
    if (rv != SECSuccess) {
        crv = sftk_MapCryptError(PORT_GetError());
        goto cleanup;
    }

    crv = sftk_comp_kem_Combine(params, &pqSecret, &tSecret, &tCipher, &tPub,
                                secret);

cleanup:
    PORT_FreeArena(ecParams->arena, PR_TRUE);
    PORT_SafeZero(ephemeralSeed, sizeof(ephemeralSeed));
    PORT_SafeZero(ephemeralBuf, sizeof(ephemeralBuf));
    PORT_SafeZero(pqSecretBuf, sizeof(pqSecretBuf));
    SECITEM_ZfreeItem(&tSecret, PR_FALSE);
    return crv;
}

/*
 * Decaps(dk, ct): expand dk, then
 *     ss_PQ = ML-KEM.Decaps(dk_PQ, ct_PQ)
 *     ss_T = ElementToSharedSecret(Exp(ct_T, sk_T))
 *
 * Note that ECDH_Derive rejects an all-zero Curve25519 result, which the
 * hybrid KEMs do not ask for: a ct_T of low order makes this fail where the
 * specification would return a shared secret.  That secret could not match
 * the sender's, so the AEAD would fail regardless; only the reported error
 * differs.  Avoiding it would need ec_Curve25519_mul, which is internal to
 * freebl and not exported to softoken.
 */
static CK_RV
sftk_comp_kem_Decapsulate(const sftkCompKemParams *params, const SECItem *value,
                          const SECItem *ciphertext, SECItem *secret)
{
    unsigned int pqCipherLen = params->cipherLen - params->tElemLen;
    ECParams *ecParams = NULL;
    unsigned char pqSecretBuf[KYBER_SHARED_SECRET_BYTES];
    SECItem pqSecret = { siBuffer, pqSecretBuf, sizeof(pqSecretBuf) };
    SECItem tSecret = { siBuffer, NULL, 0 }; /* ECDH_Derive allocates */
    SECItem pqPriv, pqPub, tPriv, tPub;
    SECItem pqCipher, tCipher;
    CK_RV crv;
    SECStatus rv;

    if (ciphertext->len != params->cipherLen) {
        return CKR_ARGUMENTS_BAD;
    }
    pqCipher = (SECItem){ siBuffer, ciphertext->data, pqCipherLen };
    tCipher = (SECItem){ siBuffer, &ciphertext->data[pqCipherLen],
                         params->tElemLen };

    crv = sftk_comp_kem_DecodeCurve(params, &ecParams);
    if (crv != CKR_OK) {
        return crv;
    }
    crv = sftk_comp_kem_ExpandValue(params, value, ecParams, &pqPriv, &pqPub,
                                    &tPriv, &tPub);
    if (crv != CKR_OK) {
        PORT_FreeArena(ecParams->arena, PR_TRUE);
        return crv;
    }

    rv = Kyber_Decapsulate(params->pqParams, &pqPriv, &pqCipher, &pqSecret);
    if (rv != SECSuccess) {
        crv = sftk_MapCryptError(PORT_GetError());
        goto cleanup;
    }
    rv = ECDH_Derive(&tCipher, ecParams, &tPriv, PR_FALSE, &tSecret);
    if (rv != SECSuccess) {
        crv = sftk_MapCryptError(PORT_GetError());
        goto cleanup;
    }

    crv = sftk_comp_kem_Combine(params, &pqSecret, &tSecret, &tCipher, &tPub,
                                secret);

cleanup:
    PORT_FreeArena(ecParams->arena, PR_TRUE);
    PORT_SafeZero(pqSecretBuf, sizeof(pqSecretBuf));
    SECITEM_ZfreeItem(&tSecret, PR_FALSE);
    SECITEM_ZfreeItem(&pqPriv, PR_FALSE);
    SECITEM_ZfreeItem(&pqPub, PR_FALSE);
    SECITEM_ZfreeItem(&tPriv, PR_FALSE);
    SECITEM_ZfreeItem(&tPub, PR_FALSE);
    return crv;
}

static PRBool
sftk_kem_ValidateMechanism(CK_MECHANISM_PTR pMechanism)
{
    if (!pMechanism) {
        return PR_FALSE;
    }
    switch (pMechanism->mechanism) {
        case CKM_NSS_ML_KEM:
        case CKM_ML_KEM:
        case CKM_COMP_KEM:
            return PR_TRUE;
        default:
            return PR_FALSE;
    }
}

static PRBool
sftk_kem_ValidateKeyType(CK_MECHANISM_PTR pMechanism, SFTKObject *key)
{
    CK_ULONG keyType;

    if (sftk_GetULongAttribute(key, CKA_KEY_TYPE, &keyType) != CKR_OK) {
        return PR_FALSE;
    }
    switch (pMechanism->mechanism) {
        case CKM_COMP_KEM:
            return keyType == CKK_COMP_KEM;
        case CKM_NSS_ML_KEM:
        case CKM_ML_KEM:
            return keyType == CKK_NSS_KYBER || keyType == CKK_NSS_ML_KEM ||
                   keyType == CKK_ML_KEM;
        default:
            return PR_FALSE;
    }
}

/* this is a generic call the returns the paramSet as a CKU_LONG. if the
 * param set is in a different attribute or mechanism structure, that would
 * be based on the mechanism. The meaning of the paramter set is alway
 * mechanism specific */
static CK_RV
sftk_kem_getParamSet(CK_MECHANISM_PTR pMechanism, SFTKObject *key,
                     CK_ULONG *paramSet)
{
    CK_RV crv = CKR_MECHANISM_INVALID;

    switch (pMechanism->mechanism) {
        case CKM_NSS_ML_KEM:
            /* CKM_NSS_ML_KEM has cases were we were given parameters from the
             * application. Retain that semantic for compatibility */
            if ((pMechanism->pParameter) &&
                pMechanism->ulParameterLen == sizeof(CK_ML_KEM_PARAMETER_SET_TYPE)) {
                PR_STATIC_ASSERT(sizeof(CK_ML_KEM_PARAMETER_SET_TYPE) == sizeof(CK_LONG));
                *paramSet = *(CK_ULONG *)pMechanism->pParameter;
                crv = CKR_OK;
                break;
            }
            /* fall through to the official PKCS #11 way of getting the
             * parameter set */
        case CKM_ML_KEM:
            crv = sftk_GetULongAttribute(key, CKA_PARAMETER_SET, paramSet);
            if (crv == CKR_OK) {
                break;
            }
            /* we accept all key types a equivalent here, so the parameter
             * set could be attached to the old vendor specific attribute.
             * We might use the vendor specific key when bypassing pairwise
             * consistency checks */
            crv = sftk_GetULongAttribute(key, CKA_NSS_PARAMETER_SET, paramSet);
            break;
        case CKM_COMP_KEM:
            crv = sftk_GetULongAttribute(key, CKA_PARAMETER_SET, paramSet);
            break;
        default:
            break;
    }
    return crv;
}

static CK_ULONG
sftk_kem_CiphertextLen(CK_MECHANISM_PTR pMechanism, CK_ULONG paramSet)
{
    /* the switch here is redundant now, but we will eventually have
     * other unrelated KEM operations and the meaning of paramSet
     * is dependent of the mechanism type (in general). Since there
     * is not overlap between the Vendor specific mechanisms here
     * and the stand ones, we'll just accept them all here. */
    switch (pMechanism->mechanism) {
        case CKM_COMP_KEM: {
            const sftkCompKemParams *compParams =
                sftk_comp_kem_GetParams(paramSet);
            if (compParams) {
                return compParams->cipherLen;
            }
            break;
        }
        case CKM_NSS_ML_KEM:
        case CKM_ML_KEM:
            switch (paramSet) {
                case CKP_ML_KEM_512:
                    return MLKEM512_CIPHERTEXT_BYTES;
                case CKP_NSS_ML_KEM_768:
                case CKP_ML_KEM_768:
                    return KYBER768_CIPHERTEXT_BYTES;
                case CKP_ML_KEM_1024:
                    return MLKEM1024_CIPHERTEXT_BYTES;
                default:
                    break;
            }
        default:
            break;
    }
    return 0;
}

/* C_Encapsulate takes a public encapsulation key hPublicKey, a secret
 * phKey, and outputs a ciphertext (i.e. encapsulaton) of this secret in
 * pCiphertext. */
CK_RV
NSC_EncapsulateKey(CK_SESSION_HANDLE hSession,
                   CK_MECHANISM_PTR pMechanism,
                   CK_OBJECT_HANDLE hPublicKey,
                   CK_ATTRIBUTE_PTR pTemplate,
                   CK_ULONG ulAttributeCount,
                   /* out */ CK_BYTE_PTR pCiphertext,
                   /* out */ CK_ULONG_PTR pulCiphertextLen,
                   /* out */ CK_OBJECT_HANDLE_PTR phKey)
{
    SFTKSession *session = NULL;
    SFTKSlot *slot = NULL;

    SFTKObject *key = NULL;
    CK_OBJECT_CLASS ckclass = CKO_SECRET_KEY;
    CK_KEY_TYPE ckkeyType = CKK_GENERIC_SECRET;

    SFTKObject *encapsulationKeyObject = NULL;
    SFTKAttribute *encapsulationKey = NULL;

    CK_RV crv;
    SFTKFreeStatus status;
    CK_ULONG paramSet = 0; /* use a generic U_LONG so we can handle
                            * different param set types based on the
                            * Mechanism value */
    KyberParams kyberParams;

    CHECK_FORK();

    if (!pMechanism || !phKey || !pulCiphertextLen) {
        return CKR_ARGUMENTS_BAD;
    }
    crv = sftk_CheckMechanismLengths(pMechanism);
    if (crv != CKR_OK) {
        return crv;
    }
    crv = sftk_CheckTemplateLengths(pTemplate, ulAttributeCount);
    if (crv != CKR_OK) {
        return crv;
    }

    if (!sftk_kem_ValidateMechanism(pMechanism)) {
        return CKR_MECHANISM_INVALID;
    }
    *phKey = CK_INVALID_HANDLE;

    session = sftk_SessionFromHandle(hSession);
    if (session == NULL) {
        return CKR_SESSION_HANDLE_INVALID;
    }
    slot = sftk_SlotFromSessionHandle(hSession);
    if (slot == NULL) {
        crv = CKR_SESSION_HANDLE_INVALID;
        goto cleanup;
    }

    key = sftk_NewObject(slot);
    if (key == NULL) {
        crv = CKR_HOST_MEMORY;
        goto cleanup;
    }
    for (unsigned long int i = 0; i < ulAttributeCount; i++) {
        crv = sftk_AddAttributeType(key, sftk_attr_expand(&pTemplate[i]));
        if (crv != CKR_OK) {
            goto cleanup;
        }
    }

    crv = sftk_defaultAttribute(key, CKA_CLASS, &ckclass, sizeof(ckclass));
    if (crv != CKR_OK) {
        goto cleanup;
    }
    crv = sftk_defaultAttribute(key, CKA_KEY_TYPE, &ckkeyType, sizeof(ckkeyType));
    if (crv != CKR_OK) {
        goto cleanup;
    }

    encapsulationKeyObject = sftk_ObjectFromHandle(hPublicKey, session);
    if (encapsulationKeyObject == NULL) {
        crv = CKR_KEY_HANDLE_INVALID;
        goto cleanup;
    }
    if (encapsulationKeyObject->objclass != CKO_PUBLIC_KEY ||
        !sftk_kem_ValidateKeyType(pMechanism, encapsulationKeyObject)) {
        crv = CKR_KEY_TYPE_INCONSISTENT;
        goto cleanup;
    }
    encapsulationKey = sftk_FindAttribute(encapsulationKeyObject, CKA_VALUE);
    if (encapsulationKey == NULL) {
        crv = CKR_KEY_HANDLE_INVALID;
        goto cleanup;
    }

    crv = sftk_kem_getParamSet(pMechanism, encapsulationKeyObject, &paramSet);
    if (crv != CKR_OK) {
        goto cleanup;
    }

    CK_ULONG ciphertextLen = sftk_kem_CiphertextLen(pMechanism, paramSet);
    if (!pCiphertext || *pulCiphertextLen < ciphertextLen || ciphertextLen == 0) {
        *pulCiphertextLen = ciphertextLen;
        crv = CKR_BUFFER_TOO_SMALL;
        goto cleanup;
    }

    SECItem ciphertext = { siBuffer, pCiphertext, ciphertextLen };
    SECItem pubKey = { siBuffer, encapsulationKey->attrib.pValue, encapsulationKey->attrib.ulValueLen };

    /* The length of secretBuf can be increased if we ever support other KEMs
     * by changing the define at the top of this file */
    uint8_t secretBuf[MAX_SHARED_SECRET_BYTES] = { 0 };
    SECItem secret = { siBuffer, secretBuf, sizeof secretBuf };

    sftk_setFIPS(key, sftk_operationIsFIPS(slot, pMechanism, CKA_ENCAPSULATE,
                                           encapsulationKeyObject, 0));
    key->source = SFTK_SOURCE_KEA;
    switch (pMechanism->mechanism) {
        case CKM_NSS_ML_KEM:
        case CKM_ML_KEM:
            PORT_Assert(secret.len >= KYBER_SHARED_SECRET_BYTES);
            kyberParams = sftk_kyber_PK11ParamToInternal(paramSet);
            SECStatus rv = Kyber_Encapsulate(kyberParams, /* seed */ NULL,
                                             &pubKey, &ciphertext, &secret);
            if (rv != SECSuccess) {
                crv = (PORT_GetError() == SEC_ERROR_INVALID_ARGS) ? CKR_ARGUMENTS_BAD : CKR_FUNCTION_FAILED;
                goto cleanup;
            }

            crv = sftk_forceAttribute(key, CKA_VALUE, sftk_item_expand(&secret));
            if (crv != CKR_OK) {
                goto cleanup;
            }

            crv = sftk_handleObject(key, session);
            if (crv != CKR_OK) {
                goto cleanup;
            }

            /* We wrote the ciphertext out directly in Kyber_Encapsulate */
            *phKey = key->handle;
            *pulCiphertextLen = ciphertext.len;
            break;
        case CKM_COMP_KEM: {
            const sftkCompKemParams *compParams =
                sftk_comp_kem_GetParams(paramSet);
            if (compParams == NULL) {
                crv = CKR_PARAMETER_SET_NOT_SUPPORTED;
                goto cleanup;
            }
            crv = sftk_comp_kem_Encapsulate(compParams, &pubKey, &ciphertext,
                                            &secret);
            if (crv != CKR_OK) {
                goto cleanup;
            }

            crv = sftk_forceAttribute(key, CKA_VALUE, sftk_item_expand(&secret));
            if (crv != CKR_OK) {
                goto cleanup;
            }

            crv = sftk_handleObject(key, session);
            if (crv != CKR_OK) {
                goto cleanup;
            }

            /* sftk_comp_kem_Encapsulate wrote the ciphertext out directly */
            *phKey = key->handle;
            *pulCiphertextLen = ciphertext.len;
            break;
        }
        default:
            crv = CKR_MECHANISM_INVALID;
            goto cleanup;
    }

cleanup:
    PORT_SafeZero(secretBuf, sizeof(secretBuf));
    if (session) {
        sftk_FreeSession(session);
    }
    if (key) {
        status = sftk_FreeObject(key);
        if (status == SFTK_DestroyFailure) {
            return CKR_DEVICE_ERROR;
        }
    }
    if (encapsulationKey) {
        sftk_FreeAttribute(encapsulationKey);
    }
    if (encapsulationKeyObject) {
        status = sftk_FreeObject(encapsulationKeyObject);
        if (status == SFTK_DestroyFailure) {
            return CKR_DEVICE_ERROR;
        }
    }
    return crv;
}

CK_RV
NSC_DecapsulateKey(CK_SESSION_HANDLE hSession,
                   CK_MECHANISM_PTR pMechanism,
                   CK_OBJECT_HANDLE hPrivateKey,
                   CK_ATTRIBUTE_PTR pTemplate,
                   CK_ULONG ulAttributeCount,
                   CK_BYTE_PTR pCiphertext,
                   CK_ULONG ulCiphertextLen,
                   /* out */ CK_OBJECT_HANDLE_PTR phKey)
{
    SFTKSession *session = NULL;
    SFTKSlot *slot = NULL;

    SFTKObject *key = NULL;
    CK_OBJECT_CLASS ckclass = CKO_SECRET_KEY;
    CK_KEY_TYPE ckkeyType = CKK_GENERIC_SECRET;

    SFTKObject *decapsulationKeyObject = NULL;
    SFTKAttribute *decapsulationKey = NULL;
    CK_ULONG paramSet = 0; /* use a generic U_LONG so we can handle
                            * different param set types based on the
                            * Mechanism value */

    CK_RV crv;
    SFTKFreeStatus status;
    KyberParams kyberParams;

    CHECK_FORK();

    if (!pMechanism || !pCiphertext || !pTemplate || !phKey) {
        return CKR_ARGUMENTS_BAD;
    }
    if (sftk_LenTooLarge(ulCiphertextLen)) {
        return CKR_ENCRYPTED_DATA_LEN_RANGE;
    }
    crv = sftk_CheckMechanismLengths(pMechanism);
    if (crv != CKR_OK) {
        return crv;
    }
    crv = sftk_CheckTemplateLengths(pTemplate, ulAttributeCount);
    if (crv != CKR_OK) {
        return crv;
    }

    if (!sftk_kem_ValidateMechanism(pMechanism)) {
        return CKR_MECHANISM_INVALID;
    }
    *phKey = CK_INVALID_HANDLE;

    session = sftk_SessionFromHandle(hSession);
    if (session == NULL) {
        return CKR_SESSION_HANDLE_INVALID;
    }
    slot = sftk_SlotFromSessionHandle(hSession);
    if (slot == NULL) {
        crv = CKR_SESSION_HANDLE_INVALID;
        goto cleanup;
    }

    key = sftk_NewObject(slot);
    if (key == NULL) {
        crv = CKR_HOST_MEMORY;
        goto cleanup;
    }
    for (unsigned long int i = 0; i < ulAttributeCount; i++) {
        crv = sftk_AddAttributeType(key, sftk_attr_expand(&pTemplate[i]));
        if (crv != CKR_OK) {
            goto cleanup;
        }
    }

    crv = sftk_defaultAttribute(key, CKA_CLASS, &ckclass, sizeof(ckclass));
    if (crv != CKR_OK) {
        goto cleanup;
    }
    crv = sftk_defaultAttribute(key, CKA_KEY_TYPE, &ckkeyType, sizeof(ckkeyType));
    if (crv != CKR_OK) {
        goto cleanup;
    }

    decapsulationKeyObject = sftk_ObjectFromHandle(hPrivateKey, session);
    if (decapsulationKeyObject == NULL) {
        crv = CKR_KEY_HANDLE_INVALID;
        goto cleanup;
    }
    if (decapsulationKeyObject->objclass != CKO_PRIVATE_KEY ||
        !sftk_kem_ValidateKeyType(pMechanism, decapsulationKeyObject)) {
        crv = CKR_KEY_TYPE_INCONSISTENT;
        goto cleanup;
    }
    decapsulationKey = sftk_FindAttribute(decapsulationKeyObject, CKA_VALUE);
    if (decapsulationKey == NULL) {
        crv = CKR_KEY_HANDLE_INVALID;
        goto cleanup;
    }

    crv = sftk_kem_getParamSet(pMechanism, decapsulationKeyObject, &paramSet);
    if (crv != CKR_OK) {
        goto cleanup;
    }

    CK_ULONG ciphertextLen = sftk_kem_CiphertextLen(pMechanism, paramSet);
    if (!pCiphertext || ulCiphertextLen != ciphertextLen || ciphertextLen == 0) {
        crv = CKR_ARGUMENTS_BAD;
        goto cleanup;
    }

    SECItem privKey = { siBuffer, decapsulationKey->attrib.pValue,
                        decapsulationKey->attrib.ulValueLen };
    SECItem ciphertext = { siBuffer, pCiphertext, ulCiphertextLen };

    /* The length of secretBuf can be increased if we ever support other KEMs
     * by changing the define at the top of this file */
    uint8_t secretBuf[MAX_SHARED_SECRET_BYTES] = { 0 };
    SECItem secret = { siBuffer, secretBuf, sizeof secretBuf };
    sftk_setFIPS(key, sftk_operationIsFIPS(slot, pMechanism, CKA_DECAPSULATE,
                                           decapsulationKeyObject, 0));
    key->source = SFTK_SOURCE_KEA;
    switch (pMechanism->mechanism) {
        case CKM_NSS_ML_KEM:
        case CKM_ML_KEM:
            kyberParams = sftk_kyber_PK11ParamToInternal(paramSet);
            PORT_Assert(secret.len >= KYBER_SHARED_SECRET_BYTES);
            SECStatus rv = Kyber_Decapsulate(kyberParams, &privKey,
                                             &ciphertext, &secret);
            if (rv != SECSuccess) {
                crv = (PORT_GetError() == SEC_ERROR_INVALID_ARGS) ? CKR_ARGUMENTS_BAD : CKR_FUNCTION_FAILED;
                goto cleanup;
            }

            crv = sftk_forceAttribute(key, CKA_VALUE, sftk_item_expand(&secret));
            if (crv != CKR_OK) {
                goto cleanup;
            }

            crv = sftk_handleObject(key, session);
            if (crv != CKR_OK) {
                goto cleanup;
            }
            *phKey = key->handle;
            break;
        case CKM_COMP_KEM: {
            const sftkCompKemParams *compParams =
                sftk_comp_kem_GetParams(paramSet);
            if (compParams == NULL) {
                crv = CKR_PARAMETER_SET_NOT_SUPPORTED;
                goto cleanup;
            }
            crv = sftk_comp_kem_Decapsulate(compParams, &privKey, &ciphertext,
                                            &secret);
            if (crv != CKR_OK) {
                goto cleanup;
            }

            crv = sftk_forceAttribute(key, CKA_VALUE, sftk_item_expand(&secret));
            if (crv != CKR_OK) {
                goto cleanup;
            }

            crv = sftk_handleObject(key, session);
            if (crv != CKR_OK) {
                goto cleanup;
            }
            *phKey = key->handle;
            break;
        }
        default:
            crv = CKR_MECHANISM_INVALID;
            goto cleanup;
    }

cleanup:
    PORT_SafeZero(secretBuf, sizeof(secretBuf));
    if (session) {
        sftk_FreeSession(session);
    }
    if (key) {
        status = sftk_FreeObject(key);
        if (status == SFTK_DestroyFailure) {
            return CKR_DEVICE_ERROR;
        }
    }
    if (decapsulationKey) {
        sftk_FreeAttribute(decapsulationKey);
    }
    if (decapsulationKeyObject) {
        status = sftk_FreeObject(decapsulationKeyObject);
        if (status == SFTK_DestroyFailure) {
            return CKR_DEVICE_ERROR;
        }
    }
    return crv;
}

/* PKCS #11 final spec moved som the the arguments around (to make
 * NSC_EncapsulateKey and NSC_DecapsulateKey match, keep the old version for
 * the vendor defined for backward compatibility */
CK_RV
NSC_Encapsulate(CK_SESSION_HANDLE hSession,
                CK_MECHANISM_PTR pMechanism,
                CK_OBJECT_HANDLE hPublicKey,
                CK_ATTRIBUTE_PTR pTemplate,
                CK_ULONG ulAttributeCount,
                /* out */ CK_OBJECT_HANDLE_PTR phKey,
                /* out */ CK_BYTE_PTR pCiphertext,
                /* out */ CK_ULONG_PTR pulCiphertextLen)
{
    return NSC_EncapsulateKey(hSession, pMechanism, hPublicKey,
                              pTemplate, ulAttributeCount,
                              pCiphertext, pulCiphertextLen, phKey);
}

CK_RV
NSC_Decapsulate(CK_SESSION_HANDLE hSession,
                CK_MECHANISM_PTR pMechanism,
                CK_OBJECT_HANDLE hPrivateKey,
                CK_BYTE_PTR pCiphertext,
                CK_ULONG ulCiphertextLen,
                CK_ATTRIBUTE_PTR pTemplate,
                CK_ULONG ulAttributeCount,
                /* out */ CK_OBJECT_HANDLE_PTR phKey)
{
    return NSC_DecapsulateKey(hSession, pMechanism, hPrivateKey, pTemplate,
                              ulAttributeCount, pCiphertext, ulCiphertextLen,
                              phKey);
}
