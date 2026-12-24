/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef SOFTOKEN_KEM_H
#define SOFTOKEN_KEM_H

#include "compkem.h"
#include "pkcs11.h"
#include "pkcs11i.h"

CK_ML_KEM_PARAMETER_SET_TYPE sftk_kyber_InternalToPK11Param(KyberParams params);
KyberParams sftk_kyber_PK11ParamToInternal(CK_ML_KEM_PARAMETER_SET_TYPE pk11ParamSet);

size_t sftk_kyber_pubKeyLen(KyberParams params);
SECItem* sftk_kyber_AllocPubKeyItem(KyberParams params, SECItem* pubkey);
SECItem* sftk_kyber_AllocPrivKeyItem(KyberParams params, SECItem* privkey);

/* Map a hybrid KEM variant to its PKCS #11 parameter set, or CKP_INVALID_ID if
 * the variant is not recognized. */
CK_COMP_KEM_PARAMETER_SET_TYPE sftk_comp_kem_InternalToPK11Param(CompKemParams params);

/* Serialized encapsulation and decapsulation key lengths for a hybrid KEM
 * parameter set, or 0 if the parameter set is not recognized. */
unsigned int sftk_comp_kem_PubKeyLen(CK_COMP_KEM_PARAMETER_SET_TYPE paramSet);
unsigned int sftk_comp_kem_PrivKeyLen(CK_COMP_KEM_PARAMETER_SET_TYPE paramSet);

/* Expand a seed into a decapsulation key. On success value is allocated and
 * owned by the caller. */
CK_RV sftk_comp_kem_SeedToValue(CK_COMP_KEM_PARAMETER_SET_TYPE paramSet,
                                const SECItem* seed, SECItem* value);

/* Derive the serialized encapsulation key from a hybrid KEM decapsulation
 * key. On success pubKey is allocated and owned by the caller. */
CK_RV sftk_comp_kem_PubKeyFromValue(CK_COMP_KEM_PARAMETER_SET_TYPE paramSet,
                                    const SECItem* value, SECItem* pubKey);

/* Populate a public key object from a hybrid KEM private key object. */
CK_RV sftk_comp_kem_PutPubKey(SFTKObject* publicKey, SFTKObject* privateKey);

CK_RV NSC_Encapsulate(CK_SESSION_HANDLE hSession,
                      CK_MECHANISM_PTR pMechanism,
                      CK_OBJECT_HANDLE hPublicKey,
                      CK_ATTRIBUTE_PTR pTemplate,
                      CK_ULONG ulAttributeCount,
                      CK_OBJECT_HANDLE_PTR phKey,
                      CK_BYTE_PTR pCiphertext,
                      CK_ULONG_PTR pulCiphertextLen);

CK_RV NSC_Decapsulate(CK_SESSION_HANDLE hSession,
                      CK_MECHANISM_PTR pMechanism,
                      CK_OBJECT_HANDLE hPrivateKey,
                      CK_BYTE_PTR pCiphertext,
                      CK_ULONG ulCiphertextLen,
                      CK_ATTRIBUTE_PTR pTemplate,
                      CK_ULONG ulAttributeCount,
                      CK_OBJECT_HANDLE_PTR phKey);

#endif // SOFTOKEN_KEM_H
