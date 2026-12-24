/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* vim: set ts=2 et sw=2 tw=80: */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <functional>
#include <memory>
#include "gtest/gtest.h"
#include "json_reader.h"
#include "nss.h"
#include "nss_scoped_ptrs.h"
#include "compkem.h"
#include "pk11hpke.h"
#include "pk11pub.h"
#include "secerr.h"
#include "sechash.h"
#include "util.h"
#include "pk11_import.h"

extern std::string g_source_dir;

namespace nss_test {

/* See note in pk11pub.h. */
#include "cpputil.h"

void Seal(const ScopedHpkeContext& cx, const std::vector<uint8_t>& aad_vec,
          const std::vector<uint8_t>& pt_vec,
          std::vector<uint8_t>* out_sealed) {
  SECItem aad_item = {siBuffer, toUcharPtr(aad_vec.data()),
                      static_cast<unsigned int>(aad_vec.size())};
  SECItem pt_item = {siBuffer, toUcharPtr(pt_vec.data()),
                     static_cast<unsigned int>(pt_vec.size())};

  SECItem* sealed_item = nullptr;
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_Seal(cx.get(), &aad_item, &pt_item, &sealed_item));
  ASSERT_NE(nullptr, sealed_item);
  ScopedSECItem sealed(sealed_item);
  out_sealed->assign(sealed->data, sealed->data + sealed->len);
}

void Open(const ScopedHpkeContext& cx, const std::vector<uint8_t>& aad_vec,
          const std::vector<uint8_t>& ct_vec,
          std::vector<uint8_t>* out_opened) {
  SECItem aad_item = {siBuffer, toUcharPtr(aad_vec.data()),
                      static_cast<unsigned int>(aad_vec.size())};
  SECItem ct_item = {siBuffer, toUcharPtr(ct_vec.data()),
                     static_cast<unsigned int>(ct_vec.size())};
  SECItem* opened_item = nullptr;
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_Open(cx.get(), &aad_item, &ct_item, &opened_item));
  ASSERT_NE(nullptr, opened_item);
  ScopedSECItem opened(opened_item);
  out_opened->assign(opened->data, opened->data + opened->len);
}

void SealOpen(const ScopedHpkeContext& sender,
              const ScopedHpkeContext& receiver,
              const std::vector<uint8_t>& msg, const std::vector<uint8_t>& aad,
              const std::vector<uint8_t>* expect) {
  std::vector<uint8_t> sealed;
  std::vector<uint8_t> opened;
  Seal(sender, aad, msg, &sealed);
  if (expect) {
    EXPECT_EQ(*expect, sealed);
  }
  Open(receiver, aad, sealed, &opened);
  EXPECT_EQ(msg, opened);
}

SECOidTag GetKemOid(HpkeKemId kem) {
  switch (kem) {
    case HpkeDhKemX25519Sha256:
      return SEC_OID_X25519;
    case HpkeDhKemP256Sha256:
      return SEC_OID_ANSIX962_EC_PRIME256V1;
    case HpkeDhKemP384Sha384:
      return SEC_OID_SECG_EC_SECP384R1;
    case HpkeDhKemP521Sha512:
      return SEC_OID_SECG_EC_SECP521R1;
    default:
      return SEC_OID_UNKNOWN;
  }
}

// A FIPS token only makes sensitive keys.
static PK11AttrFlags KeySensitivity() {
  return PK11_IsFIPS() ? PK11_ATTR_SENSITIVE : PK11_ATTR_INSENSITIVE;
}

// The hybrid KEMs have no PKCS #8 form, and a FIPS token takes no raw
// private key templates, so there is no way to import one there.
static bool CanImportPrivateKey(HpkeKemId kem) {
  return !(PK11_IsFIPS() && kem == HpkeKemMlkem768X25519);
}

bool GenerateKeyPair(ScopedSECKEYPublicKey& pub_key,
                     ScopedSECKEYPrivateKey& priv_key,
                     HpkeKemId kem = HpkeDhKemX25519Sha256,
                     SECOidTag kemOid = SEC_OID_UNKNOWN,
                     CK_MECHANISM_TYPE mech = 0) {
  ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
  if (!slot) {
    ADD_FAILURE() << "Couldn't get slot";
    return false;
  }

  if (kem == HpkeKemMlkem768X25519) {
    CK_COMP_KEM_PARAMETER_SET_TYPE param_set = CKP_COMP_KEM_MLKEM768_X25519;
    SECKEYPublicKey* comp_pub = nullptr;
    SECKEYPrivateKey* comp_priv = PK11_GenerateKeyPairWithOpFlags(
        slot.get(), CKM_COMP_KEM_KEY_PAIR_GEN, &param_set, &comp_pub,
        PK11_ATTR_SESSION | PK11_ATTR_PUBLIC | KeySensitivity(),
        CKF_ENCAPSULATE | CKF_DECAPSULATE, CKF_ENCAPSULATE | CKF_DECAPSULATE,
        nullptr);
    if (!comp_priv || !comp_pub) {
      ADD_FAILURE() << "hybrid KEM keygen failed: " << PORT_GetError();
      return false;
    }
    pub_key.reset(comp_pub);
    priv_key.reset(comp_priv);
    return true;
  }

  unsigned char param_buf[65];
  SECItem params = {siBuffer, param_buf, sizeof(param_buf)};
  if (kemOid == SEC_OID_UNKNOWN) {
    kemOid = GetKemOid(kem);
  }
  SECOidData* oid_data = SECOID_FindOIDByTag(kemOid);
  if (!oid_data) {
    ADD_FAILURE() << "Couldn't get oid_data";
    return false;
  }
  params.data[0] = SEC_ASN1_OBJECT_ID;
  params.data[1] = oid_data->oid.len;
  memcpy(params.data + 2, oid_data->oid.data, oid_data->oid.len);
  params.len = oid_data->oid.len + 2;

  if (!mech) {
    // mech 0 is CKM_RSA_PKCS_KEY_PAIR_GEN, but we won't be using that.
    switch (kem) {
      case HpkeDhKemX25519Sha256:
        mech = CKM_EC_MONTGOMERY_KEY_PAIR_GEN;
        break;
      case HpkeDhKemP256Sha256:
      case HpkeDhKemP384Sha384:
      case HpkeDhKemP521Sha512:
        mech = CKM_EC_KEY_PAIR_GEN;
        break;
      default:
        ADD_FAILURE() << "unknown mechanism for kem";
        return false;
    }
  }

  SECKEYPublicKey* pub_tmp;
  SECKEYPrivateKey* priv_tmp;
  priv_tmp = PK11_GenerateKeyPair(slot.get(), mech, &params, &pub_tmp, PR_FALSE,
                                  PR_TRUE, nullptr);
  if (!pub_tmp || !priv_tmp) {
    ADD_FAILURE() << "PK11_GenerateKeyPair failed: " << PORT_GetError();
    return false;
  }

  pub_key.reset(pub_tmp);
  priv_key.reset(priv_tmp);
  return true;
}

void MakeEphemeralContexts(ScopedHpkeContext& sender,
                           ScopedHpkeContext& receiver,
                           HpkeModeId mode = HpkeModeBase,
                           HpkeKemId kem = HpkeDhKemX25519Sha256,
                           HpkeKdfId kdf = HpkeKdfHkdfSha256,
                           HpkeAeadId aead = HpkeAeadAes128Gcm) {
  // Generate a PSK, if the mode calls for it.
  PRUint8 psk_id_buf[] = {'p', 's', 'k', '-', 'i', 'd'};
  SECItem psk_id = {siBuffer, psk_id_buf, sizeof(psk_id_buf)};
  SECItem* psk_id_item = (mode == HpkeModePsk) ? &psk_id : nullptr;
  ScopedPK11SymKey psk;
  if (mode == HpkeModePsk) {
    ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
    ASSERT_TRUE(slot);
    PK11SymKey* tmp_psk =
        PK11_KeyGen(slot.get(), CKM_HKDF_DERIVE, nullptr, 16, nullptr);
    ASSERT_NE(nullptr, tmp_psk);
    psk.reset(tmp_psk);
  }

  sender.reset(PK11_HPKE_NewContext(kem, kdf, aead, psk.get(), psk_id_item));
  receiver.reset(PK11_HPKE_NewContext(kem, kdf, aead, psk.get(), psk_id_item));
  ASSERT_TRUE(sender);
  ASSERT_TRUE(receiver);
}

class HpkeTest {
 protected:
  void CheckEquality(const std::vector<uint8_t>& expected, SECItem* actual) {
    if (!actual) {
      EXPECT_TRUE(expected.empty());
      return;
    }
    std::vector<uint8_t> vact(actual->data, actual->data + actual->len);
    EXPECT_EQ(expected, vact);
  }

  void CheckEquality(SECItem* expected, SECItem* actual) {
    EXPECT_EQ(!!expected, !!actual);
    if (expected && actual) {
      EXPECT_EQ(expected->len, actual->len);
      if (expected->len == actual->len) {
        EXPECT_EQ(0, memcmp(expected->data, actual->data, actual->len));
      }
    }
  }

  void CheckEquality(const std::vector<uint8_t>& expected, PK11SymKey* actual) {
    if (!actual) {
      EXPECT_TRUE(expected.empty());
      return;
    }
    SECStatus rv = nss_test::ExtractKeyValue(actual);
    EXPECT_EQ(SECSuccess, rv);
    if (rv != SECSuccess) {
      return;
    }
    SECItem* rawkey = nss_test::GetKeyData(actual);
    CheckEquality(expected, rawkey);
  }

  void CheckEquality(PK11SymKey* expected, PK11SymKey* actual) {
    if (!actual || !expected) {
      EXPECT_EQ(!!expected, !!actual);
      return;
    }
    SECStatus rv = nss_test::ExtractKeyValue(expected);
    EXPECT_EQ(SECSuccess, rv);
    if (rv != SECSuccess) {
      return;
    }
    SECItem* raw = nss_test::GetKeyData(expected);
    ASSERT_NE(nullptr, raw);
    ASSERT_NE(nullptr, raw->data);
    std::vector<uint8_t> expected_vec(raw->data, raw->data + raw->len);
    CheckEquality(expected_vec, actual);
  }

  /* The hybrid KEMs have no PKCS #8 form, so their decapsulation key is
   * imported straight from the seed via a PKCS #11 template. */
  static SECKEYPrivateKey* ImportCompKemPrivateKey(
      const ScopedPK11SlotInfo& slot, const std::vector<uint8_t>& seed) {
    CK_OBJECT_CLASS cls = CKO_PRIVATE_KEY;
    CK_KEY_TYPE key_type = CKK_COMP_KEM;
    CK_COMP_KEM_PARAMETER_SET_TYPE param_set = CKP_COMP_KEM_MLKEM768_X25519;
    CK_BBOOL ck_true = CK_TRUE;
    CK_BBOOL ck_false = CK_FALSE;
    CK_ATTRIBUTE templ[] = {
        {CKA_CLASS, &cls, sizeof(cls)},
        {CKA_KEY_TYPE, &key_type, sizeof(key_type)},
        {CKA_PARAMETER_SET, &param_set, sizeof(param_set)},
        {CKA_TOKEN, &ck_false, sizeof(ck_false)},
        {CKA_PRIVATE, &ck_false, sizeof(ck_false)},
        {CKA_SENSITIVE, &ck_false, sizeof(ck_false)},
        {CKA_DECAPSULATE, &ck_true, sizeof(ck_true)},
        {CKA_SEED, toUcharPtr(seed.data()), static_cast<CK_ULONG>(seed.size())},
    };
    return PK11_CreatePrivateKeyFromTemplate(slot.get(), templ,
                                             PR_ARRAY_SIZE(templ), nullptr);
  }

  void ExportSecret(const ScopedHpkeContext& receiver,
                    ScopedPK11SymKey& exported) {
    std::vector<uint8_t> context = {'c', 't', 'x', 't'};
    SECItem context_item = {siBuffer, context.data(),
                            static_cast<unsigned int>(context.size())};
    PK11SymKey* tmp_exported = nullptr;
    ASSERT_EQ(SECSuccess, PK11_HPKE_ExportSecret(receiver.get(), &context_item,
                                                 64, &tmp_exported));
    exported.reset(tmp_exported);
  }

  void ExportImportRecvContext(ScopedHpkeContext& scoped_cx,
                               PK11SymKey* wrapping_key) {
    SECItem* tmp_exported = nullptr;
    EXPECT_EQ(SECSuccess, PK11_HPKE_ExportContext(scoped_cx.get(), wrapping_key,
                                                  &tmp_exported));
    EXPECT_NE(nullptr, tmp_exported);
    ScopedSECItem context(tmp_exported);
    scoped_cx.reset();

    HpkeContext* tmp_imported =
        PK11_HPKE_ImportContext(context.get(), wrapping_key);
    EXPECT_NE(nullptr, tmp_imported);
    scoped_cx.reset(tmp_imported);
  }

  void SetUpEphemeralContexts(ScopedHpkeContext& sender,
                              ScopedHpkeContext& receiver,
                              HpkeModeId mode = HpkeModeBase,
                              HpkeKemId kem = HpkeDhKemX25519Sha256,
                              HpkeKdfId kdf = HpkeKdfHkdfSha256,
                              HpkeAeadId aead = HpkeAeadAes128Gcm) {
    ASSERT_NO_FATAL_FAILURE(
        MakeEphemeralContexts(sender, receiver, mode, kem, kdf, aead));

    std::vector<uint8_t> info = {'t', 'e', 's', 't', '-', 'i', 'n', 'f', 'o'};
    SECItem info_item = {siBuffer, info.data(),
                         static_cast<unsigned int>(info.size())};

    ScopedSECKEYPublicKey pub_key_r;
    ScopedSECKEYPrivateKey priv_key_r;
    ASSERT_TRUE(GenerateKeyPair(pub_key_r, priv_key_r, kem));
    EXPECT_EQ(SECSuccess, PK11_HPKE_SetupS(sender.get(), nullptr, nullptr,
                                           pub_key_r.get(), &info_item));

    const SECItem* enc = PK11_HPKE_GetEncapPubKey(sender.get());
    EXPECT_NE(nullptr, enc);
    EXPECT_EQ(SECSuccess, PK11_HPKE_SetupR(
                              receiver.get(), pub_key_r.get(), priv_key_r.get(),
                              const_cast<SECItem*>(enc), &info_item));
  }
};

struct HpkeEncryptVector {
  std::vector<uint8_t> pt;
  std::vector<uint8_t> aad;
  std::vector<uint8_t> ct;

  static std::vector<HpkeEncryptVector> ReadVec(JsonReader& r) {
    std::vector<HpkeEncryptVector> all;

    while (r.NextItemArray()) {
      HpkeEncryptVector enc;
      while (r.NextItem()) {
        std::string n = r.ReadLabel();
        if (n == "") {
          break;
        }
        /* "plaintext"/"ciphertext" in the preprocessed form,
         * "pt"/"ct" in the official form. */
        if (n == "plaintext" || n == "pt") {
          enc.pt = r.ReadHex();
        } else if (n == "aad") {
          enc.aad = r.ReadHex();
        } else if (n == "ciphertext" || n == "ct") {
          enc.ct = r.ReadHex();
        } else {
          r.SkipValue();
        }
      }
      all.push_back(enc);
    }

    return all;
  }
};

struct HpkeExportVector {
  std::vector<uint8_t> ctxt;
  size_t len;
  std::vector<uint8_t> exported;

  static std::vector<HpkeExportVector> ReadVec(JsonReader& r) {
    std::vector<HpkeExportVector> all;

    while (r.NextItemArray()) {
      HpkeExportVector exp;
      while (r.NextItem()) {
        std::string n = r.ReadLabel();
        if (n == "") {
          break;
        }
        if (n == "exporter_context") {
          exp.ctxt = r.ReadHex();
        } else if (n == "L") {
          exp.len = r.ReadInt();
        } else if (n == "exported_value") {
          exp.exported = r.ReadHex();
        } else {
          r.SkipValue();
        }
      }
      all.push_back(exp);
    }

    return all;
  }
};

struct HpkeVector {
  uint32_t test_id;
  HpkeModeId mode;
  HpkeKemId kem_id;
  HpkeKdfId kdf_id;
  HpkeAeadId aead_id;
  std::vector<uint8_t> info;
  std::vector<uint8_t> priv_e;
  std::vector<uint8_t> priv_r;
  std::vector<uint8_t> psk;
  std::vector<uint8_t> psk_id;
  std::vector<uint8_t> enc;
  std::vector<uint8_t> key;
  std::vector<uint8_t> nonce;
  std::vector<HpkeEncryptVector> encryptions;
  std::vector<HpkeExportVector> exports;
  /* Some vector sets (the official form) only provide the ephemeral key as
   * ikmE, not as skEm/pkEm, so the sender flow can't be reproduced
   * deterministically. Those are validated via the receiver (decap) flow. */
  bool has_sender_keys;

  /* Serialize a private key in whatever form its KEM's import path takes:
   * a DER PrivateKeyInfo for the DH-KEMs, and for the hybrid KEMs the bare
   * seed, since they have no PKCS #8 encoding. */
  static std::vector<uint8_t> EncodePrivateKey(HpkeKemId kem,
                                               const std::vector<uint8_t>& sk,
                                               const std::vector<uint8_t>& pk) {
    std::vector<uint8_t> v;
    if (kem == HpkeKemMlkem768X25519) {
      EXPECT_EQ(COMP_KEM_SEED_BYTES, sk.size());
      return sk;
    }
    switch (kem) {
      case HpkeDhKemX25519Sha256:
        EXPECT_EQ(32U, sk.size());
        v.assign(
            // PrivateKeyInfo SEQUENCE (97 bytes of content).
            {0x30, 0x61,
             // version INTEGER 0
             0x02, 0x01, 0x00,
             // privateKeyAlgorithm: ecPublicKey + X25519
             0x30, 0x0e, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
             0x06, 0x03, 0x2b, 0x65, 0x6e,
             // privateKey OCTET STRING wrapping the ECPrivateKey (74 bytes)
             0x04, 0x4c,
             // ECPrivateKey SEQUENCE (172 bytes of content)
             0x30, 0x4a,
             // version INTEGER 1
             0x02, 0x01, 0x01,
             // privateKey OCTET STRING (32 bytes)
             0x04, 0x20});
        break;

      case HpkeDhKemP256Sha256:
        EXPECT_EQ(32U, sk.size());
        v.assign(
            // PrivateKeyInfo SEQUENCE (135 bytes of content).
            {0x30, 0x81, 0x87,
             // version INTEGER 0
             0x02, 0x01, 0x00,
             // privateKeyAlgorithm: ecPublicKey + prime256v1
             0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
             0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07,
             // privateKey OCTET STRING wrapping the ECPrivateKey (109 bytes)
             0x04, 0x6d,
             // ECPrivateKey SEQUENCE (107 bytes of content)
             0x30, 0x6b,
             // version INTEGER 1
             0x02, 0x01, 0x01,
             // privateKey OCTET STRING (32 bytes)
             0x04, 0x20});
        break;

      case HpkeDhKemP384Sha384:
        EXPECT_EQ(48U, sk.size());
        v.assign(
            // PrivateKeyInfo SEQUENCE (182 bytes of content).
            {0x30, 0x81, 0xb6,
             // version INTEGER 0
             0x02, 0x01, 0x00,
             // privateKeyAlgorithm: ecPublicKey + secp384r1
             0x30, 0x10, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
             0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x22,
             // privateKey OCTET STRING wrapping the ECPrivateKey (158 bytes)
             0x04, 0x81, 0x9e,
             // ECPrivateKey SEQUENCE (155 bytes of content)
             0x30, 0x81, 0x9b,
             // version INTEGER 1
             0x02, 0x01, 0x01,
             // privateKey OCTET STRING (48 bytes)
             0x04, 0x30});
        break;

      default:
        ADD_FAILURE() << "Unsupported KEM";
        return v;
    }
    v.insert(v.end(), sk.begin(), sk.end());

    switch (kem) {
      case HpkeDhKemX25519Sha256:
        EXPECT_EQ(32U, pk.size());
        // publicKey [1] EXPLICIT BIT STRING (32-byte point, 0 unused bits)
        v.insert(v.end(), {0xa1, 0x23, 0x03, 0x21, 0x00});
        break;

      case HpkeDhKemP256Sha256:
        EXPECT_EQ(65U, pk.size());
        // publicKey [1] EXPLICIT BIT STRING (65-byte point, 0 unused bits)
        v.insert(v.end(), {0xa1, 0x44, 0x03, 0x42, 0x00});
        break;

      case HpkeDhKemP384Sha384:
        EXPECT_EQ(97U, pk.size());
        // publicKey [1] EXPLICIT BIT STRING (97-byte point, 0 unused bits)
        v.insert(v.end(), {0xa1, 0x64, 0x03, 0x62, 0x00});
        break;

      default:
        break;  // unreachable
    }
    v.insert(v.end(), pk.begin(), pk.end());
    return v;
  }

  static std::vector<HpkeVector> Read(JsonReader& r) {
    std::vector<HpkeVector> all_tests;
    uint32_t test_id = 0;

    while (r.NextItemArray()) {
      HpkeVector vec = {0};
      uint32_t fields = 0;
      /* skEm/pkEm are intentionally not required: the official vector form
       * only provides the ephemeral key as ikmE. Vectors that omit them are
       * exercised through the receiver (decap) flow instead. */
      enum class RequiredFields { mode, kem, kdf, aead, skRm, pkRm, all };
      std::vector<uint8_t> sk_e, pk_e, sk_r, pk_r;
      test_id++;

      while (r.NextItem()) {
        std::string n = r.ReadLabel();
        if (n == "") {
          break;
        }
        if (n == "mode") {
          vec.mode = static_cast<HpkeModeId>(r.ReadInt());
          fields |= 1 << static_cast<uint32_t>(RequiredFields::mode);
        } else if (n == "kem_id") {
          vec.kem_id = static_cast<HpkeKemId>(r.ReadInt());
          fields |= 1 << static_cast<uint32_t>(RequiredFields::kem);
        } else if (n == "kdf_id") {
          vec.kdf_id = static_cast<HpkeKdfId>(r.ReadInt());
          fields |= 1 << static_cast<uint32_t>(RequiredFields::kdf);
        } else if (n == "aead_id") {
          vec.aead_id = static_cast<HpkeAeadId>(r.ReadInt());
          fields |= 1 << static_cast<uint32_t>(RequiredFields::aead);
        } else if (n == "info") {
          vec.info = r.ReadHex();
        } else if (n == "skEm") {
          sk_e = r.ReadHex();
        } else if (n == "pkEm") {
          pk_e = r.ReadHex();
        } else if (n == "skRm") {
          sk_r = r.ReadHex();
          fields |= 1 << static_cast<uint32_t>(RequiredFields::skRm);
        } else if (n == "pkRm") {
          pk_r = r.ReadHex();
          fields |= 1 << static_cast<uint32_t>(RequiredFields::pkRm);
        } else if (n == "psk") {
          vec.psk = r.ReadHex();
        } else if (n == "psk_id") {
          vec.psk_id = r.ReadHex();
        } else if (n == "enc") {
          vec.enc = r.ReadHex();
        } else if (n == "key") {
          vec.key = r.ReadHex();
        } else if (n == "base_nonce") {
          vec.nonce = r.ReadHex();
        } else if (n == "encryptions") {
          vec.encryptions = HpkeEncryptVector::ReadVec(r);
        } else if (n == "exports") {
          vec.exports = HpkeExportVector::ReadVec(r);
        } else {
          r.SkipValue();
        }
      }

      if (fields != (1 << static_cast<uint32_t>(RequiredFields::all)) - 1) {
        std::cerr << "Skipping entry " << test_id << " for missing fields"
                  << std::endl;
        continue;
      }
      // Skip modes and configurations we don't support.
      if (vec.mode != HpkeModeBase && vec.mode != HpkeModePsk) {
        continue;
      }
      SECStatus rv =
          PK11_HPKE_ValidateParameters(vec.kem_id, vec.kdf_id, vec.aead_id);
      if (rv != SECSuccess) {
        continue;
      }

      vec.test_id = test_id;
      vec.has_sender_keys = !sk_e.empty() && !pk_e.empty();
      if (vec.has_sender_keys) {
        vec.priv_e = HpkeVector::EncodePrivateKey(vec.kem_id, sk_e, pk_e);
      }
      vec.priv_r = HpkeVector::EncodePrivateKey(vec.kem_id, sk_r, pk_r);
      all_tests.push_back(vec);
    }

    return all_tests;
  }
};

class TestVectors : public HpkeTest, public ::testing::Test {
  struct Endpoint {
    bool init(const HpkeVector& vec, const std::vector<uint8_t>& sk_data) {
      ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
      if (!slot) {
        ADD_FAILURE() << "No slot";
        return false;
      }

      cx_ = Endpoint::MakeContext(slot, vec);

      SECKEYPrivateKey* sk = nullptr;
      if (vec.kem_id == HpkeKemMlkem768X25519) {
        sk = ImportCompKemPrivateKey(slot, sk_data);
      } else {
        SECItem item = {siBuffer, toUcharPtr(sk_data.data()),
                        static_cast<unsigned int>(sk_data.size())};
        SECStatus rv = nss_test::ImportDERPrivateKeyInfoAndReturnKey(
            slot.get(), &item, nullptr, nullptr, false, false, KU_ALL, &sk,
            nullptr);
        if (rv != SECSuccess) {
          sk = nullptr;
        }
      }
      if (!sk) {
        ADD_FAILURE() << "Failed to import secret";
        return false;
      }
      sk_.reset(sk);
      SECKEYPublicKey* pk = SECKEY_ConvertToPublicKey(sk_.get());
      pk_.reset(pk);
      return cx_ && sk_ && pk_;
    }

    static ScopedHpkeContext MakeContext(const ScopedPK11SlotInfo& slot,
                                         const HpkeVector& vec) {
      ScopedPK11SymKey psk = Endpoint::ReadPsk(slot, vec);
      SECItem psk_id_item = {siBuffer, toUcharPtr(vec.psk_id.data()),
                             static_cast<unsigned int>(vec.psk_id.size())};
      SECItem* psk_id = psk ? &psk_id_item : nullptr;
      return ScopedHpkeContext(PK11_HPKE_NewContext(
          vec.kem_id, vec.kdf_id, vec.aead_id, psk.get(), psk_id));
    }

    static ScopedPK11SymKey ReadPsk(const ScopedPK11SlotInfo& slot,
                                    const HpkeVector& vec) {
      ScopedPK11SymKey psk;
      if (!vec.psk.empty()) {
        SECItem psk_item = {siBuffer, toUcharPtr(vec.psk.data()),
                            static_cast<unsigned int>(vec.psk.size())};
        PK11SymKey* psk_key = nss_test::ImportSymKey(
            slot.get(), CKM_HKDF_KEY_GEN, PK11_OriginUnwrap, CKA_WRAP,
            &psk_item, nullptr);
        EXPECT_NE(nullptr, psk_key);
        psk.reset(psk_key);
      }
      return psk;
    }

    ScopedHpkeContext cx_;
    ScopedSECKEYPublicKey pk_;
    ScopedSECKEYPrivateKey sk_;
  };

 protected:
  void TestExports(const HpkeVector& vec, const Endpoint& sender,
                   const Endpoint& receiver) {
    for (auto& exp : vec.exports) {
      SECItem context_item = {siBuffer, toUcharPtr(exp.ctxt.data()),
                              static_cast<unsigned int>(exp.ctxt.size())};
      PK11SymKey* actual_r = nullptr;
      PK11SymKey* actual_s = nullptr;
      ASSERT_EQ(SECSuccess,
                PK11_HPKE_ExportSecret(sender.cx_.get(), &context_item, exp.len,
                                       &actual_s));
      ASSERT_EQ(SECSuccess,
                PK11_HPKE_ExportSecret(receiver.cx_.get(), &context_item,
                                       exp.len, &actual_r));
      ScopedPK11SymKey scoped_act_s(actual_s);
      ScopedPK11SymKey scoped_act_r(actual_r);
      CheckEquality(exp.exported, scoped_act_s.get());
      CheckEquality(exp.exported, scoped_act_r.get());
    }
  }

  void TestEncryptions(const HpkeVector& vec, const Endpoint& sender,
                       const Endpoint& receiver) {
    for (auto& enc : vec.encryptions) {
      SealOpen(sender.cx_, receiver.cx_, enc.pt, enc.aad, &enc.ct);
    }
  }

  /* When only receiver key material is available, validate the known-answer
   * ciphertexts by decrypting them. Encryptions are consecutive from
   * sequence 0, matching the receiver's per-Open nonce increment. */
  void TestDecryptions(const HpkeVector& vec, const Endpoint& receiver) {
    for (auto& enc : vec.encryptions) {
      std::vector<uint8_t> opened;
      Open(receiver.cx_, enc.aad, enc.ct, &opened);
      EXPECT_EQ(enc.pt, opened);
    }
  }

  void TestExportsReceiver(const HpkeVector& vec, const Endpoint& receiver) {
    for (auto& exp : vec.exports) {
      SECItem context_item = {siBuffer, toUcharPtr(exp.ctxt.data()),
                              static_cast<unsigned int>(exp.ctxt.size())};
      PK11SymKey* actual_r = nullptr;
      ASSERT_EQ(SECSuccess,
                PK11_HPKE_ExportSecret(receiver.cx_.get(), &context_item,
                                       exp.len, &actual_r));
      ScopedPK11SymKey scoped_act_r(actual_r);
      CheckEquality(exp.exported, scoped_act_r.get());
    }
  }

  void SetupS(const ScopedHpkeContext& cx, const ScopedSECKEYPublicKey& pkE,
              const ScopedSECKEYPrivateKey& skE,
              const ScopedSECKEYPublicKey& pkR,
              const std::vector<uint8_t>& info) {
    SECItem info_item = {siBuffer, toUcharPtr(info.data()),
                         static_cast<unsigned int>(info.size())};
    EXPECT_EQ(SECSuccess, PK11_HPKE_SetupS(cx.get(), pkE.get(), skE.get(),
                                           pkR.get(), &info_item));
  }

  void SetupR(const ScopedHpkeContext& cx, const ScopedSECKEYPublicKey& pkR,
              const ScopedSECKEYPrivateKey& skR,
              const std::vector<uint8_t>& enc,
              const std::vector<uint8_t>& info) {
    SECItem enc_item = {siBuffer, toUcharPtr(enc.data()),
                        static_cast<unsigned int>(enc.size())};
    SECItem info_item = {siBuffer, toUcharPtr(info.data()),
                         static_cast<unsigned int>(info.size())};
    EXPECT_EQ(SECSuccess, PK11_HPKE_SetupR(cx.get(), pkR.get(), skR.get(),
                                           &enc_item, &info_item));
  }

  void SetupSenderReceiver(const HpkeVector& vec, const Endpoint& sender,
                           const Endpoint& receiver) {
    SetupS(sender.cx_, sender.pk_, sender.sk_, receiver.pk_, vec.info);

    unsigned int len = 0;
    ASSERT_EQ(SECSuccess, PK11_HPKE_Serialize(sender.pk_.get(), NULL, &len, 0));
    std::vector<uint8_t> buf(static_cast<size_t>(len));

    SECItem encap_item = {siBuffer, buf.data(), len};
    ASSERT_EQ(SECSuccess, PK11_HPKE_Serialize(sender.pk_.get(), encap_item.data,
                                              &encap_item.len, len));
    CheckEquality(vec.enc, &encap_item);
    SetupR(receiver.cx_, receiver.pk_, receiver.sk_, vec.enc, vec.info);
  }

  void RunTestVector(const HpkeVector& vec) {
    SCOPED_TRACE(vec.test_id);
    Endpoint receiver;
    ASSERT_TRUE(receiver.init(vec, vec.priv_r));

    if (vec.has_sender_keys) {
      /* Full sender + receiver flow, including deterministic enc. */
      Endpoint sender;
      ASSERT_TRUE(sender.init(vec, vec.priv_e));
      SetupSenderReceiver(vec, sender, receiver);
      TestEncryptions(vec, sender, receiver);
      TestExports(vec, sender, receiver);
    } else {
      /* Receiver-only flow: decapsulate the provided enc and validate the
       * known-answer ciphertexts and exports. */
      SetupR(receiver.cx_, receiver.pk_, receiver.sk_, vec.enc, vec.info);
      TestDecryptions(vec, receiver);
      TestExportsReceiver(vec, receiver);
    }
  }
};

TEST_F(TestVectors, HpkeVectors) {
  /* Vectors for suites this build does not support are dropped silently,
   * so each file has a count of how many should run. Update these
   * when a KEM, KDF or AEAD is added. */
  static const struct {
    const char* file;
    size_t expected;
  } kFiles[] = {
      {"/hpke-vectors.json", 24},       // from RFC 9180
      {"/hpke-vectors-decap.json", 6},  // from draft-ietf-hpke-hpke
      {"/hpke-vectors-pq.json", 1},     // from draft-ietf-hpke-pq
  };

  for (const auto& f : kFiles) {
    SCOPED_TRACE(f.file);
    JsonReader r(::g_source_dir + f.file);
    auto all_tests = HpkeVector::Read(r);
    EXPECT_EQ(f.expected, all_tests.size())
        << "unexpected number of usable vectors in " << f.file;
    for (auto& vec : all_tests) {
      if (!CanImportPrivateKey(vec.kem_id)) {
        continue;
      }
      std::cout << "HPKE vector " << f.file << " " << vec.test_id << std::endl;
      RunTestVector(vec);
    }
  }
}

struct WycheproofHpkeDecryption {
  std::vector<uint8_t> aad;
  std::vector<uint8_t> ct;
  std::vector<uint8_t> pt;
  bool valid;
};

struct WycheproofHpkeCase {
  uint64_t id;
  bool valid;
  bool acceptable;
  std::vector<uint8_t> skRm;
  std::vector<uint8_t> pkRm;
  std::vector<uint8_t> skEm;
  std::vector<uint8_t> info;
  std::vector<uint8_t> aad;
  std::vector<uint8_t> pt;
  std::vector<uint8_t> enc;
  std::vector<uint8_t> ct;
  std::vector<WycheproofHpkeDecryption> decryptions;
};

struct WycheproofHpkeGroup {
  HpkeKemId kem;
  HpkeKdfId kdf;
  HpkeAeadId aead;
};

class WycheproofHpke : public HpkeTest, public ::testing::Test {
 protected:
  typedef std::function<void(const WycheproofHpkeGroup&,
                             const WycheproofHpkeCase&)>
      CaseRunner;

  static void ReadDecryptions(JsonReader& r,
                              std::vector<WycheproofHpkeDecryption>* out) {
    while (r.NextItemArray()) {
      WycheproofHpkeDecryption d = {};
      while (r.NextItem()) {
        std::string n = r.ReadLabel();
        if (n == "") {
          break;
        }
        if (n == "aad") {
          d.aad = r.ReadHex();
        } else if (n == "ct") {
          d.ct = r.ReadHex();
        } else if (n == "pt") {
          d.pt = r.ReadHex();
        } else if (n == "result") {
          d.valid = r.ReadString() == "valid";
        } else if (n == "sequenceNumber") {
          r.SkipValue();
        } else {
          FAIL() << "unknown decryption key: " << n;
        }
      }
      out->push_back(d);
    }
  }

  static void ReadCaseAttr(WycheproofHpkeCase& t, const std::string& n,
                           JsonReader& r) {
    if (n == "skRm") {
      t.skRm = r.ReadHex();
    } else if (n == "pkRm") {
      t.pkRm = r.ReadHex();
    } else if (n == "skEm") {
      t.skEm = r.ReadHex();
    } else if (n == "info") {
      t.info = r.ReadHex();
    } else if (n == "aad") {
      t.aad = r.ReadHex();
    } else if (n == "pt") {
      t.pt = r.ReadHex();
    } else if (n == "enc") {
      t.enc = r.ReadHex();
    } else if (n == "ct") {
      t.ct = r.ReadHex();
    } else if (n == "decryptions") {
      ReadDecryptions(r, &t.decryptions);
    } else if (n == "ikmE") {
      r.SkipValue();
    } else {
      FAIL() << "unknown test key: " << n;
    }
  }

  void RunFile(const std::string& name, const std::string& schema,
               const std::string& type, const CaseRunner& run_case,
               const std::string& dir = "source_vectors") {
    auto group_handler = [&](JsonReader& r) {
      WycheproofHpkeGroup group = {};
      std::vector<WycheproofHpkeCase> tests;
      while (r.NextItem()) {
        std::string n = r.ReadLabel();
        if (n == "") {
          break;
        }
        if (n == "type") {
          ASSERT_EQ(type, r.ReadString());
        } else if (n == "kemId") {
          group.kem = static_cast<HpkeKemId>(r.ReadInt());
        } else if (n == "kdfId") {
          group.kdf = static_cast<HpkeKdfId>(r.ReadInt());
        } else if (n == "aeadId") {
          group.aead = static_cast<HpkeAeadId>(r.ReadInt());
        } else if (n == "source" || n == "kem" || n == "kdf" || n == "aead") {
          r.SkipValue();
        } else if (n == "tests") {
          WycheproofReadTests(
              r, &tests, ReadCaseAttr, false,
              [](WycheproofHpkeCase& t, const std::string& result,
                 const std::vector<std::string>&) {
                t.acceptable = result == "acceptable";
              });
        } else {
          FAIL() << "unknown label in group: " << n;
        }
      }

      if (PK11_HPKE_ValidateParameters(group.kem, group.kdf, group.aead) !=
          SECSuccess) {
        std::cout << "Skipping unsupported suite " << group.kem << "/"
                  << group.kdf << "/" << group.aead << std::endl;
        return;
      }
      for (const auto& t : tests) {
        SCOPED_TRACE(t.id);
        run_case(group, t);
      }
    };
    WycheproofHeader(name, "HPKE", schema, group_handler, dir);
  }

  ScopedSECKEYPrivateKey ImportPrivateKey(HpkeKemId kem,
                                          const std::vector<uint8_t>& sk,
                                          const std::vector<uint8_t>& pk) {
    ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
    EXPECT_TRUE(slot);
    if (kem == HpkeKemMlkem768X25519) {
      return ScopedSECKEYPrivateKey(ImportCompKemPrivateKey(slot, sk));
    }
    std::vector<uint8_t> der = HpkeVector::EncodePrivateKey(kem, sk, pk);
    SECItem item = {siBuffer, der.data(),
                    static_cast<unsigned int>(der.size())};
    SECKEYPrivateKey* key = nullptr;
    SECStatus rv = nss_test::ImportDERPrivateKeyInfoAndReturnKey(
        slot.get(), &item, nullptr, nullptr, false, false, KU_ALL, &key,
        nullptr);
    EXPECT_EQ(SECSuccess, rv);
    return ScopedSECKEYPrivateKey(rv == SECSuccess ? key : nullptr);
  }

  ScopedHpkeContext NewContext(const WycheproofHpkeGroup& g) {
    ScopedHpkeContext cx(
        PK11_HPKE_NewContext(g.kem, g.kdf, g.aead, nullptr, nullptr));
    EXPECT_TRUE(cx);
    return cx;
  }

  static SECItem ToItem(const std::vector<uint8_t>& v) {
    return {siBuffer, toUcharPtr(v.data()),
            static_cast<unsigned int>(v.size())};
  }

  bool TryOpen(const ScopedHpkeContext& cx, const std::vector<uint8_t>& aad,
               const std::vector<uint8_t>& ct, std::vector<uint8_t>* out) {
    SECItem aad_item = ToItem(aad);
    SECItem ct_item = ToItem(ct);
    SECItem* opened = nullptr;
    if (PK11_HPKE_Open(cx.get(), &aad_item, &ct_item, &opened) != SECSuccess) {
      return false;
    }
    ScopedSECItem scoped(opened);
    out->assign(opened->data, opened->data + opened->len);
    return true;
  }

  bool SetupReceiver(const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t,
                     ScopedHpkeContext* cx) {
    ScopedSECKEYPrivateKey sk = ImportPrivateKey(g.kem, t.skRm, t.pkRm);
    if (!sk) {
      return false;
    }
    ScopedSECKEYPublicKey pk(SECKEY_ConvertToPublicKey(sk.get()));
    EXPECT_TRUE(pk);
    *cx = NewContext(g);
    SECItem enc = ToItem(t.enc);
    SECItem info = ToItem(t.info);
    return PK11_HPKE_SetupR(cx->get(), pk.get(), sk.get(), &enc, &info) ==
           SECSuccess;
  }

  void RunDecrypt(const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
    ScopedHpkeContext cx;
    bool ok = SetupReceiver(g, t, &cx);
    if (t.valid) {
      ASSERT_TRUE(ok);
    }
    if (!ok) {
      return;
    }
    std::vector<uint8_t> opened;
    if (TryOpen(cx, t.aad, t.ct, &opened)) {
      EXPECT_TRUE(t.valid || t.acceptable);
      EXPECT_EQ(t.pt, opened);
    } else {
      EXPECT_FALSE(t.valid);
    }
  }

  void RunSequence(const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
    ScopedHpkeContext cx;
    ASSERT_TRUE(SetupReceiver(g, t, &cx));
    size_t i = 0;
    for (const auto& d : t.decryptions) {
      SCOPED_TRACE(i++);
      std::vector<uint8_t> opened;
      bool ok = TryOpen(cx, d.aad, d.ct, &opened);
      EXPECT_EQ(d.valid, ok);
      if (ok && d.valid) {
        EXPECT_EQ(d.pt, opened);
      }
    }
  }

  void RoundTrip(const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t,
                 const ScopedHpkeContext& sender) {
    std::vector<uint8_t> sealed;
    Seal(sender, t.aad, t.pt, &sealed);
    const SECItem* enc = PK11_HPKE_GetEncapPubKey(sender.get());
    ASSERT_NE(nullptr, enc);
    WycheproofHpkeCase rt = t;
    rt.enc.assign(enc->data, enc->data + enc->len);
    ScopedHpkeContext receiver;
    ASSERT_TRUE(SetupReceiver(g, rt, &receiver));
    std::vector<uint8_t> opened;
    ASSERT_TRUE(TryOpen(receiver, t.aad, sealed, &opened));
    EXPECT_EQ(t.pt, opened);
  }

  void RunEncap(const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
    ScopedHpkeContext cx = NewContext(g);
    ASSERT_TRUE(cx);
    SECKEYPublicKey* pk_tmp = nullptr;
    if (PK11_HPKE_Deserialize(cx.get(), t.pkRm.data(),
                              static_cast<unsigned int>(t.pkRm.size()),
                              &pk_tmp) != SECSuccess) {
      EXPECT_FALSE(t.valid);
      return;
    }
    ScopedSECKEYPublicKey pk_r(pk_tmp);

    ScopedSECKEYPrivateKey sk_e;
    ScopedSECKEYPublicKey pk_e;
    bool deterministic = !t.enc.empty() && !t.skEm.empty();
    if (deterministic) {
      sk_e = ImportPrivateKey(g.kem, t.skEm, t.enc);
      ASSERT_TRUE(sk_e);
      pk_e.reset(SECKEY_ConvertToPublicKey(sk_e.get()));
      ASSERT_TRUE(pk_e);
    }

    SECItem info = ToItem(t.info);
    SECStatus rv =
        PK11_HPKE_SetupS(cx.get(), pk_e.get(), sk_e.get(), pk_r.get(), &info);
    if (rv != SECSuccess) {
      EXPECT_FALSE(t.valid);
      return;
    }
    EXPECT_TRUE(t.valid || t.acceptable);
    if (!deterministic) {
      if (t.valid && !t.skRm.empty() && CanImportPrivateKey(g.kem)) {
        RoundTrip(g, t, cx);
      }
      return;
    }
    CheckEquality(t.enc,
                  const_cast<SECItem*>(PK11_HPKE_GetEncapPubKey(cx.get())));
    std::vector<uint8_t> sealed;
    Seal(cx, t.aad, t.pt, &sealed);
    EXPECT_EQ(t.ct, sealed);
  }
};

TEST_F(WycheproofHpke, X25519Decrypt) {
  RunFile("hpke_x25519_decrypt", "hpke_decrypt_test_schema.json", "HpkeTest",
          [this](const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
            RunDecrypt(g, t);
          });
}

TEST_F(WycheproofHpke, X25519Encap) {
  RunFile("hpke_x25519_encap", "hpke_encap_test_schema.json", "HpkeEncapTest",
          [this](const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
            RunEncap(g, t);
          });
}

TEST_F(WycheproofHpke, X25519Sequence) {
  RunFile("hpke_x25519_sequence", "hpke_sequence_test_schema.json",
          "HpkeSequenceTest",
          [this](const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
            RunSequence(g, t);
          });
}

TEST_F(WycheproofHpke, MlKem768X25519Decrypt) {
  if (!CanImportPrivateKey(HpkeKemMlkem768X25519)) {
    GTEST_SKIP() << "FIPS tokens take no raw private key templates";
  }
  RunFile(
      "hpke_mlkem768_x25519_decrypt", "hpke_decrypt_test_schema.json",
      "HpkeTest",
      [this](const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
        RunDecrypt(g, t);
      },
      "nss_vectors");
}

TEST_F(WycheproofHpke, MlKem768X25519Encap) {
  RunFile(
      "hpke_mlkem768_x25519_encap", "hpke_encap_test_schema.json",
      "HpkeEncapTest",
      [this](const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
        RunEncap(g, t);
      },
      "nss_vectors");
}

TEST_F(WycheproofHpke, MlKem768X25519Sequence) {
  if (!CanImportPrivateKey(HpkeKemMlkem768X25519)) {
    GTEST_SKIP() << "FIPS tokens take no raw private key templates";
  }
  RunFile(
      "hpke_mlkem768_x25519_sequence", "hpke_sequence_test_schema.json",
      "HpkeSequenceTest",
      [this](const WycheproofHpkeGroup& g, const WycheproofHpkeCase& t) {
        RunSequence(g, t);
      },
      "nss_vectors");
}

class ModeParameterizedTest
    : public HpkeTest,
      public ::testing::TestWithParam<
          std::tuple<HpkeModeId, HpkeKemId, HpkeKdfId, HpkeAeadId>> {};

static const HpkeModeId kHpkeModesAll[] = {HpkeModeBase, HpkeModePsk};
static const HpkeKemId kHpkeKemIdsAll[] = {
    HpkeDhKemX25519Sha256, HpkeDhKemP256Sha256, HpkeDhKemP384Sha384,
    HpkeKemMlkem768X25519};
static const HpkeKdfId kHpkeKdfIdsAll[] = {HpkeKdfHkdfSha256, HpkeKdfHkdfSha384,
                                           HpkeKdfHkdfSha512};
static const HpkeAeadId kHpkeAeadIdsAll[] = {HpkeAeadAes128Gcm,
                                             HpkeAeadChaCha20Poly1305};

INSTANTIATE_TEST_SUITE_P(
    Pk11Hpke, ModeParameterizedTest,
    ::testing::Combine(::testing::ValuesIn(kHpkeModesAll),
                       ::testing::ValuesIn(kHpkeKemIdsAll),
                       ::testing::ValuesIn(kHpkeKdfIdsAll),
                       ::testing::ValuesIn(kHpkeAeadIdsAll)));

TEST_P(ModeParameterizedTest, BadEncapsulatedPubKey) {
  ScopedHpkeContext sender(
      PK11_HPKE_NewContext(std::get<1>(GetParam()), std::get<2>(GetParam()),
                           std::get<3>(GetParam()), nullptr, nullptr));
  ScopedHpkeContext receiver(
      PK11_HPKE_NewContext(std::get<1>(GetParam()), std::get<2>(GetParam()),
                           std::get<3>(GetParam()), nullptr, nullptr));

  SECKEYPublicKey* tmp_pub_key;
  ScopedSECKEYPublicKey pub_key;
  ScopedSECKEYPrivateKey priv_key;
  ASSERT_TRUE(GenerateKeyPair(pub_key, priv_key, std::get<1>(GetParam())));

  SECItem empty = {siBuffer, nullptr, 0};
  unsigned int len = 0;
  ASSERT_EQ(SECSuccess, PK11_HPKE_Serialize(pub_key.get(), NULL, &len, 0));
  const unsigned int kExtra = 5;
  std::vector<uint8_t> buf(len + kExtra, 0);
  SECItem short_encap = {siBuffer, buf.data(), 1};
  SECItem long_encap = {siBuffer, buf.data(), len + kExtra};

  // An empty buffer is rejected as a bad argument.
  EXPECT_EQ(SECFailure, PK11_HPKE_Deserialize(sender.get(), empty.data,
                                              empty.len, &tmp_pub_key));
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());

  // A serialized public key is a fixed length, so anything else is rejected
  // when it is parsed rather than surfacing later as a crypto failure.
  EXPECT_EQ(SECFailure, PK11_HPKE_Deserialize(sender.get(), short_encap.data,
                                              short_encap.len, &tmp_pub_key));
  EXPECT_EQ(SEC_ERROR_BAD_KEY, PORT_GetError());
  EXPECT_EQ(SECFailure, PK11_HPKE_Deserialize(sender.get(), long_encap.data,
                                              long_encap.len, &tmp_pub_key));
  EXPECT_EQ(SEC_ERROR_BAD_KEY, PORT_GetError());

  // The same for a receiver. The reported error depends on the KEM: for a
  // DH-KEM enc is a public key and is deserialized, whereas for a KEM it is a
  // ciphertext and only its length is checked.
  EXPECT_EQ(SECFailure, PK11_HPKE_SetupR(sender.get(), pub_key.get(),
                                         priv_key.get(), &empty, &empty));
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());
  EXPECT_EQ(SECFailure, PK11_HPKE_SetupR(sender.get(), pub_key.get(),
                                         priv_key.get(), &short_encap, &empty));
  EXPECT_EQ(SECFailure, PK11_HPKE_SetupR(sender.get(), pub_key.get(),
                                         priv_key.get(), &long_encap, &empty));

  // A missing recipient public key is an argument error, not a crash.
  EXPECT_EQ(SECFailure, PK11_HPKE_SetupR(sender.get(), nullptr, priv_key.get(),
                                         &empty, &empty));
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());
}

TEST_P(ModeParameterizedTest, ContextExportImportEncrypt) {
  if (PK11_IsFIPS()) {
    GTEST_SKIP() << "FIPS tokens can't export an unwrapped context";
  }
  std::vector<uint8_t> msg = {'s', 'e', 'c', 'r', 'e', 't'};
  std::vector<uint8_t> aad = {'a', 'a', 'd'};

  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  SetUpEphemeralContexts(sender, receiver, std::get<0>(GetParam()),
                         std::get<1>(GetParam()), std::get<2>(GetParam()),
                         std::get<3>(GetParam()));
  SealOpen(sender, receiver, msg, aad, nullptr);
  ExportImportRecvContext(receiver, nullptr);
  SealOpen(sender, receiver, msg, aad, nullptr);
}

TEST_P(ModeParameterizedTest, ContextExportImportExport) {
  if (PK11_IsFIPS()) {
    GTEST_SKIP() << "FIPS tokens can't export an unwrapped context";
  }
  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  ScopedPK11SymKey sender_export;
  ScopedPK11SymKey receiver_export;
  ScopedPK11SymKey receiver_reexport;
  SetUpEphemeralContexts(sender, receiver, std::get<0>(GetParam()),
                         std::get<1>(GetParam()), std::get<2>(GetParam()),
                         std::get<3>(GetParam()));
  ExportSecret(sender, sender_export);
  ExportSecret(receiver, receiver_export);
  CheckEquality(sender_export.get(), receiver_export.get());
  ExportImportRecvContext(receiver, nullptr);
  ExportSecret(receiver, receiver_reexport);
  CheckEquality(receiver_export.get(), receiver_reexport.get());
}

TEST_P(ModeParameterizedTest, ContextExportImportWithWrap) {
  std::vector<uint8_t> msg = {'s', 'e', 'c', 'r', 'e', 't'};
  std::vector<uint8_t> aad = {'a', 'a', 'd'};

  // Generate a wrapping key, then use it for export.
  ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
  ASSERT_TRUE(slot);
  ScopedPK11SymKey kek(
      PK11_KeyGen(slot.get(), CKM_AES_CBC, nullptr, 16, nullptr));
  ASSERT_NE(nullptr, kek);

  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  SetUpEphemeralContexts(sender, receiver, std::get<0>(GetParam()),
                         std::get<1>(GetParam()), std::get<2>(GetParam()),
                         std::get<3>(GetParam()));
  SealOpen(sender, receiver, msg, aad, nullptr);
  ExportImportRecvContext(receiver, kek.get());
  SealOpen(sender, receiver, msg, aad, nullptr);
}

TEST_P(ModeParameterizedTest, ExportSenderContext) {
  std::vector<uint8_t> msg = {'s', 'e', 'c', 'r', 'e', 't'};
  std::vector<uint8_t> aad = {'a', 'a', 'd'};

  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  SetUpEphemeralContexts(sender, receiver, std::get<0>(GetParam()),
                         std::get<1>(GetParam()), std::get<2>(GetParam()),
                         std::get<3>(GetParam()));

  SECItem* tmp_exported = nullptr;
  EXPECT_EQ(SECFailure,
            PK11_HPKE_ExportContext(sender.get(), nullptr, &tmp_exported));
  EXPECT_EQ(nullptr, tmp_exported);
  EXPECT_EQ(SEC_ERROR_NOT_A_RECIPIENT, PORT_GetError());
}

// Lengths too large for PK11_AEADOp are rejected before the input is read, so
// a small buffer with an oversized length is enough to exercise the check.
TEST_P(ModeParameterizedTest, OversizedInput) {
  std::vector<uint8_t> msg = {'s', 'e', 'c', 'r', 'e', 't'};
  std::vector<uint8_t> aad = {'a', 'a', 'd'};
  uint8_t buf[32] = {0};

  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  SetUpEphemeralContexts(sender, receiver, std::get<0>(GetParam()),
                         std::get<1>(GetParam()), std::get<2>(GetParam()),
                         std::get<3>(GetParam()));

  const unsigned int kOversizedLens[] = {0xfffffff0, 0xffffffff, 0x80000000,
                                         0x7ffffff0};
  for (unsigned int len : kOversizedLens) {
    SECItem big_item = {siBuffer, buf, len};
    SECItem* tmp_out = nullptr;
    EXPECT_EQ(SECFailure,
              PK11_HPKE_Seal(sender.get(), nullptr, &big_item, &tmp_out));
    EXPECT_EQ(SEC_ERROR_INPUT_LEN, PORT_GetError());
    EXPECT_EQ(nullptr, tmp_out);
    if (len > 0x7fffffff) {
      EXPECT_EQ(SECFailure,
                PK11_HPKE_Open(receiver.get(), nullptr, &big_item, &tmp_out));
      EXPECT_EQ(SEC_ERROR_INPUT_LEN, PORT_GetError());
      EXPECT_EQ(nullptr, tmp_out);

      // Oversized AAD. The input is long enough to hold a tag.
      SECItem small_item = {siBuffer, buf, sizeof(buf)};
      EXPECT_EQ(SECFailure,
                PK11_HPKE_Seal(sender.get(), &big_item, &small_item, &tmp_out));
      EXPECT_EQ(SEC_ERROR_INPUT_LEN, PORT_GetError());
      EXPECT_EQ(nullptr, tmp_out);
      EXPECT_EQ(SECFailure, PK11_HPKE_Open(receiver.get(), &big_item,
                                           &small_item, &tmp_out));
      EXPECT_EQ(SEC_ERROR_INPUT_LEN, PORT_GetError());
      EXPECT_EQ(nullptr, tmp_out);
    }
  }

  // The contexts remain usable and in sync.
  SealOpen(sender, receiver, msg, aad, nullptr);
}

TEST_P(ModeParameterizedTest, ContextUnwrapBadKey) {
  std::vector<uint8_t> msg = {'s', 'e', 'c', 'r', 'e', 't'};
  std::vector<uint8_t> aad = {'a', 'a', 'd'};

  // Generate a wrapping key, then use it for export.
  ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
  ASSERT_TRUE(slot);
  ScopedPK11SymKey kek(
      PK11_KeyGen(slot.get(), CKM_AES_CBC, nullptr, 16, nullptr));
  ASSERT_NE(nullptr, kek);
  ScopedPK11SymKey not_kek(
      PK11_KeyGen(slot.get(), CKM_AES_CBC, nullptr, 16, nullptr));
  ASSERT_NE(nullptr, not_kek);
  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;

  SetUpEphemeralContexts(sender, receiver, std::get<0>(GetParam()),
                         std::get<1>(GetParam()), std::get<2>(GetParam()),
                         std::get<3>(GetParam()));

  SECItem* tmp_exported = nullptr;
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_ExportContext(receiver.get(), kek.get(), &tmp_exported));
  EXPECT_NE(nullptr, tmp_exported);
  ScopedSECItem context(tmp_exported);

  EXPECT_EQ(nullptr, PK11_HPKE_ImportContext(context.get(), not_kek.get()));
  EXPECT_EQ(SEC_ERROR_BAD_DATA, PORT_GetError());
}

TEST_P(ModeParameterizedTest, EphemeralKeys) {
  std::vector<uint8_t> msg = {'s', 'e', 'c', 'r', 'e', 't'};
  std::vector<uint8_t> aad = {'a', 'a', 'd'};
  SECItem msg_item = {siBuffer, msg.data(),
                      static_cast<unsigned int>(msg.size())};
  SECItem aad_item = {siBuffer, aad.data(),
                      static_cast<unsigned int>(aad.size())};
  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  SetUpEphemeralContexts(sender, receiver, std::get<0>(GetParam()),
                         std::get<1>(GetParam()), std::get<2>(GetParam()),
                         std::get<3>(GetParam()));

  SealOpen(sender, receiver, msg, aad, nullptr);

  // Seal for negative tests
  SECItem* tmp_sealed = nullptr;
  SECItem* tmp_unsealed = nullptr;
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_Seal(sender.get(), &aad_item, &msg_item, &tmp_sealed));
  ASSERT_NE(nullptr, tmp_sealed);
  ScopedSECItem sealed(tmp_sealed);

  // Drop AAD
  EXPECT_EQ(SECFailure, PK11_HPKE_Open(receiver.get(), nullptr, sealed.get(),
                                       &tmp_unsealed));
  EXPECT_EQ(SEC_ERROR_BAD_DATA, PORT_GetError());
  EXPECT_EQ(nullptr, tmp_unsealed);

  // Modify AAD
  aad_item.data[0] ^= 0xff;
  EXPECT_EQ(SECFailure, PK11_HPKE_Open(receiver.get(), &aad_item, sealed.get(),
                                       &tmp_unsealed));
  EXPECT_EQ(SEC_ERROR_BAD_DATA, PORT_GetError());
  EXPECT_EQ(nullptr, tmp_unsealed);
  aad_item.data[0] ^= 0xff;

  // Modify ciphertext
  sealed->data[0] ^= 0xff;
  EXPECT_EQ(SECFailure, PK11_HPKE_Open(receiver.get(), &aad_item, sealed.get(),
                                       &tmp_unsealed));
  EXPECT_EQ(SEC_ERROR_BAD_DATA, PORT_GetError());
  EXPECT_EQ(nullptr, tmp_unsealed);
  sealed->data[0] ^= 0xff;

  EXPECT_EQ(SECSuccess, PK11_HPKE_Open(receiver.get(), &aad_item, sealed.get(),
                                       &tmp_unsealed));
  EXPECT_NE(nullptr, tmp_unsealed);
  ScopedSECItem unsealed(tmp_unsealed);
  CheckEquality(&msg_item, unsealed.get());
}

class HpkeParamsTest : public ::testing::Test {};

// A KEM has no ephemeral key pair to inject: the randomness for encapsulation
// belongs to the KEM. Supplying one has to be refused rather than ignored.
TEST_F(HpkeParamsTest, KemRejectsSenderKeyPair) {
  ScopedHpkeContext sender(
      PK11_HPKE_NewContext(HpkeKemMlkem768X25519, HpkeKdfHkdfSha256,
                           HpkeAeadAes128Gcm, nullptr, nullptr));
  ASSERT_TRUE(sender);

  ScopedSECKEYPublicKey pub_key;
  ScopedSECKEYPrivateKey priv_key;
  ASSERT_TRUE(GenerateKeyPair(pub_key, priv_key, HpkeKemMlkem768X25519));

  SECItem empty = {siBuffer, nullptr, 0};
  EXPECT_EQ(SECFailure,
            PK11_HPKE_SetupS(sender.get(), pub_key.get(), priv_key.get(),
                             pub_key.get(), &empty));
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());
}

// PK11_HPKE_ValidateKeys checks each key against the KEM, but not that the two
// keys are a matching pair; that is up to the caller.
TEST_F(HpkeParamsTest, ValidateKeys) {
  ScopedSECKEYPublicKey x25519_pub;
  ScopedSECKEYPrivateKey x25519_priv;
  ASSERT_TRUE(GenerateKeyPair(x25519_pub, x25519_priv, HpkeDhKemX25519Sha256));
  ScopedSECKEYPublicKey p256_pub;
  ScopedSECKEYPrivateKey p256_priv;
  ASSERT_TRUE(GenerateKeyPair(p256_pub, p256_priv, HpkeDhKemP256Sha256));
  ScopedSECKEYPublicKey p384_pub;
  ScopedSECKEYPrivateKey p384_priv;
  ASSERT_TRUE(GenerateKeyPair(p384_pub, p384_priv, HpkeDhKemP384Sha384));
  ScopedSECKEYPublicKey comp_pub;
  ScopedSECKEYPrivateKey comp_priv;
  ASSERT_TRUE(GenerateKeyPair(comp_pub, comp_priv, HpkeKemMlkem768X25519));

  EXPECT_EQ(SECSuccess,
            PK11_HPKE_ValidateKeys(HpkeDhKemX25519Sha256, x25519_pub.get(),
                                   x25519_priv.get()));
  EXPECT_EQ(SECSuccess, PK11_HPKE_ValidateKeys(HpkeDhKemX25519Sha256,
                                               x25519_pub.get(), nullptr));
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_ValidateKeys(HpkeDhKemP256Sha256, p256_pub.get(),
                                   p256_priv.get()));
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_ValidateKeys(HpkeKemMlkem768X25519, comp_pub.get(),
                                   comp_priv.get()));

  // Not a matching pair, but each key suits the KEM.
  ScopedSECKEYPublicKey other_pub;
  ScopedSECKEYPrivateKey other_priv;
  ASSERT_TRUE(GenerateKeyPair(other_pub, other_priv, HpkeDhKemX25519Sha256));
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_ValidateKeys(HpkeDhKemX25519Sha256, x25519_pub.get(),
                                   other_priv.get()));

  struct {
    HpkeKemId kem;
    SECKEYPublicKey* pub;
    SECKEYPrivateKey* priv;
  } bad[] = {
      {HpkeDhKemX25519Sha256, comp_pub.get(), nullptr},
      {HpkeDhKemX25519Sha256, x25519_pub.get(), comp_priv.get()},
      {HpkeDhKemP256Sha256, p384_pub.get(), nullptr},
      {HpkeDhKemP256Sha256, p256_pub.get(), p384_priv.get()},
      {HpkeDhKemP384Sha384, p384_pub.get(), p256_priv.get()},
      {HpkeKemMlkem768X25519, x25519_pub.get(), nullptr},
      {HpkeKemMlkem768X25519, comp_pub.get(), x25519_priv.get()},
  };
  for (size_t i = 0; i < PR_ARRAY_SIZE(bad); ++i) {
    EXPECT_EQ(SECFailure,
              PK11_HPKE_ValidateKeys(bad[i].kem, bad[i].pub, bad[i].priv))
        << "case " << i;
    EXPECT_EQ(SEC_ERROR_BAD_KEY, PORT_GetError()) << "case " << i;
  }

  EXPECT_EQ(SECFailure,
            PK11_HPKE_ValidateKeys(static_cast<HpkeKemId>(0xffff),
                                   x25519_pub.get(), x25519_priv.get()));
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());
  EXPECT_EQ(SECFailure, PK11_HPKE_ValidateKeys(HpkeDhKemX25519Sha256, nullptr,
                                               x25519_priv.get()));
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());
}

// The shared secret must stay extractable for every KEM: tls13_EchKeyLog
// reads it to write the SSLKEYLOGFILE ECH_SECRET line. Neither Encap path asks
// the token for a particular sensitivity, so this pins that the default is
// usable.
TEST_P(ModeParameterizedTest, SharedSecretIsExtractable) {
  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  ASSERT_NO_FATAL_FAILURE(SetUpEphemeralContexts(
      sender, receiver, std::get<0>(GetParam()), std::get<1>(GetParam()),
      std::get<2>(GetParam()), std::get<3>(GetParam())));

  for (const ScopedHpkeContext& cx : {std::cref(sender), std::cref(receiver)}) {
    PK11SymKey* secret = PK11_HPKE_GetSharedSecret(cx.get());
    ASSERT_NE(nullptr, secret);
    ASSERT_EQ(SECSuccess, nss_test::ExtractKeyValue(secret))
        << PORT_ErrorToName(PORT_GetError());
    SECItem* data = nss_test::GetKeyData(secret);
    ASSERT_NE(nullptr, data);
    EXPECT_NE(0U, data->len);
  }
}

TEST_F(HpkeParamsTest, InvalidContextParams) {
  HpkeContext* cx =
      PK11_HPKE_NewContext(static_cast<HpkeKemId>(0xff), HpkeKdfHkdfSha256,
                           HpkeAeadChaCha20Poly1305, nullptr, nullptr);
  EXPECT_EQ(nullptr, cx);
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());

  cx = PK11_HPKE_NewContext(HpkeDhKemX25519Sha256, static_cast<HpkeKdfId>(0xff),
                            HpkeAeadChaCha20Poly1305, nullptr, nullptr);
  EXPECT_EQ(nullptr, cx);
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());
  cx = PK11_HPKE_NewContext(HpkeDhKemX25519Sha256, HpkeKdfHkdfSha256,
                            static_cast<HpkeAeadId>(0xff), nullptr, nullptr);
  EXPECT_EQ(nullptr, cx);
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());
}

TEST_F(HpkeParamsTest, InvalidReceiverKeyType) {
  ScopedHpkeContext sender(
      PK11_HPKE_NewContext(HpkeDhKemX25519Sha256, HpkeKdfHkdfSha256,
                           HpkeAeadChaCha20Poly1305, nullptr, nullptr));
  ASSERT_TRUE(!!sender);

  ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
  if (!slot) {
    ADD_FAILURE() << "No slot";
    return;
  }

  // Give the client an RSA key
  PK11RSAGenParams rsa_param;
  rsa_param.keySizeInBits = 1024;
  rsa_param.pe = 65537L;
  SECKEYPublicKey* pub_tmp;
  ScopedSECKEYPublicKey pub_key;
  ScopedSECKEYPrivateKey priv_key(
      PK11_GenerateKeyPair(slot.get(), CKM_RSA_PKCS_KEY_PAIR_GEN, &rsa_param,
                           &pub_tmp, PR_FALSE, PK11_IsFIPS(), nullptr));
  ASSERT_NE(nullptr, priv_key);
  ASSERT_NE(nullptr, pub_tmp);
  pub_key.reset(pub_tmp);

  SECItem info_item = {siBuffer, nullptr, 0};
  EXPECT_EQ(SECFailure, PK11_HPKE_SetupS(sender.get(), nullptr, nullptr,
                                         pub_key.get(), &info_item));
  EXPECT_EQ(SEC_ERROR_BAD_KEY, PORT_GetError());

  // Try with an unexpected curve
  StackSECItem ecParams;
  SECOidData* oidData = SECOID_FindOIDByTag(SEC_OID_ANSIX962_EC_PRIME256V1);
  ASSERT_NE(oidData, nullptr);
  if (!SECITEM_AllocItem(nullptr, &ecParams, (2 + oidData->oid.len))) {
    FAIL() << "Couldn't allocate memory for OID.";
  }
  ecParams.data[0] = SEC_ASN1_OBJECT_ID;
  ecParams.data[1] = oidData->oid.len;
  memcpy(ecParams.data + 2, oidData->oid.data, oidData->oid.len);

  priv_key.reset(PK11_GenerateKeyPair(slot.get(), CKM_EC_KEY_PAIR_GEN,
                                      &ecParams, &pub_tmp, PR_FALSE,
                                      PK11_IsFIPS(), nullptr));
  ASSERT_NE(nullptr, priv_key);
  ASSERT_NE(nullptr, pub_tmp);
  pub_key.reset(pub_tmp);
  EXPECT_EQ(SECFailure, PK11_HPKE_SetupS(sender.get(), nullptr, nullptr,
                                         pub_key.get(), &info_item));
  EXPECT_EQ(SEC_ERROR_BAD_KEY, PORT_GetError());
}

TEST_F(HpkeParamsTest, SetupLargeInfoLen) {
  ScopedHpkeContext sender(
      PK11_HPKE_NewContext(HpkeDhKemX25519Sha256, HpkeKdfHkdfSha256,
                           HpkeAeadAes128Gcm, nullptr, nullptr));
  ASSERT_TRUE(sender);

  ScopedSECKEYPublicKey pub_key_r;
  ScopedSECKEYPrivateKey priv_key_r;
  ASSERT_TRUE(GenerateKeyPair(pub_key_r, priv_key_r));

  // info->len near UINT_MAX must be rejected before reaching
  // pk11_hpke_MakeExtractLabel
  uint8_t info_data = 0;
  SECItem oversized_info = {siBuffer, &info_data, 0xFFFFFFE7U};
  EXPECT_EQ(SECFailure, PK11_HPKE_SetupS(sender.get(), nullptr, nullptr,
                                         pub_key_r.get(), &oversized_info));
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());

  // SetupR is also affected; use a valid sender to obtain enc first
  ScopedHpkeContext sender2(
      PK11_HPKE_NewContext(HpkeDhKemX25519Sha256, HpkeKdfHkdfSha256,
                           HpkeAeadAes128Gcm, nullptr, nullptr));
  ASSERT_TRUE(sender2);
  SECItem valid_info = {siBuffer, &info_data, 1};
  EXPECT_EQ(SECSuccess, PK11_HPKE_SetupS(sender2.get(), nullptr, nullptr,
                                         pub_key_r.get(), &valid_info));
  const SECItem* enc = PK11_HPKE_GetEncapPubKey(sender2.get());
  ASSERT_NE(nullptr, enc);

  ScopedHpkeContext receiver(
      PK11_HPKE_NewContext(HpkeDhKemX25519Sha256, HpkeKdfHkdfSha256,
                           HpkeAeadAes128Gcm, nullptr, nullptr));
  ASSERT_TRUE(receiver);
  EXPECT_EQ(SECFailure,
            PK11_HPKE_SetupR(receiver.get(), pub_key_r.get(), priv_key_r.get(),
                             const_cast<SECItem*>(enc), &oversized_info));
  EXPECT_EQ(SEC_ERROR_INVALID_ARGS, PORT_GetError());
}

// When using X25519, it should be valid to use a key pair that is generated
// using a pure EC mechanism, rather than an `ecMontKey`.
TEST_F(HpkeParamsTest, KeyTypeMismatched) {
  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  ASSERT_NO_FATAL_FAILURE(MakeEphemeralContexts(sender, receiver, HpkeModeBase,
                                                HpkeDhKemX25519Sha256));

  std::vector<uint8_t> info = {'i', 'n', 'f', 'o'};
  SECItem info_item = {siBuffer, info.data(),
                       static_cast<unsigned int>(info.size())};

  ScopedSECKEYPublicKey pub_key_r;
  ScopedSECKEYPrivateKey priv_key_r;
  ASSERT_TRUE(GenerateKeyPair(pub_key_r, priv_key_r, HpkeDhKemX25519Sha256,
                              SEC_OID_UNKNOWN, CKM_EC_KEY_PAIR_GEN));
  EXPECT_EQ(SECSuccess, PK11_HPKE_SetupS(sender.get(), nullptr, nullptr,
                                         pub_key_r.get(), &info_item));

  const SECItem* enc = PK11_HPKE_GetEncapPubKey(sender.get());
  EXPECT_NE(nullptr, enc);
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_SetupR(receiver.get(), pub_key_r.get(), priv_key_r.get(),
                             const_cast<SECItem*>(enc), &info_item));

  std::vector<uint8_t> msg = {'s', 'e', 'c', 'r', 'e', 't'};
  std::vector<uint8_t> aad = {'a', 'a', 'd'};
  SealOpen(sender, receiver, msg, aad, nullptr);
}

// When using X25519, it should be valid to use a key pair that is generated
// using SEC_OID_CURVE25519, rather than SEC_OID_X25519.
TEST_F(HpkeParamsTest, KemOidMismatched) {
  ScopedHpkeContext sender;
  ScopedHpkeContext receiver;
  ASSERT_NO_FATAL_FAILURE(MakeEphemeralContexts(sender, receiver, HpkeModeBase,
                                                HpkeDhKemX25519Sha256));

  std::vector<uint8_t> info = {'i', 'n', 'f', 'o'};
  SECItem info_item = {siBuffer, info.data(),
                       static_cast<unsigned int>(info.size())};

  ScopedSECKEYPublicKey pub_key_r;
  ScopedSECKEYPrivateKey priv_key_r;
  ASSERT_TRUE(GenerateKeyPair(pub_key_r, priv_key_r, HpkeDhKemX25519Sha256,
                              SEC_OID_CURVE25519));
  EXPECT_EQ(SECSuccess, PK11_HPKE_SetupS(sender.get(), nullptr, nullptr,
                                         pub_key_r.get(), &info_item));

  const SECItem* enc = PK11_HPKE_GetEncapPubKey(sender.get());
  EXPECT_NE(nullptr, enc);
  EXPECT_EQ(SECSuccess,
            PK11_HPKE_SetupR(receiver.get(), pub_key_r.get(), priv_key_r.get(),
                             const_cast<SECItem*>(enc), &info_item));

  std::vector<uint8_t> msg = {'s', 'e', 'c', 'r', 'e', 't'};
  std::vector<uint8_t> aad = {'a', 'a', 'd'};
  SealOpen(sender, receiver, msg, aad, nullptr);
}

TEST_F(HpkeParamsTest, RejectInvalidExporterSecret) {
  // clang-format off
  uint8_t serializedBytes[] = {
    0x02, // version
    0x00, 0x10, // kemParams id = HpkeDhKemP256Sha256
    0x00, 0x01, // kdfParams id = HpkeKdfHkdfSha256
    0x00, 0x01, // aeadParams id = HpkeAeadAes128Gcm
    0x00, 0x01, // mode = psk
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // sequence number
    0x00, 0x20, // sender public key len
    // sender public key
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x0c, // base nonce len
    // base nonce
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x10, // key len
    // key
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, // exporter secret len
    // exporter secret
    0x00,
  };
  // clang-format on

  const SECItem serializedContext = {siBuffer, serializedBytes,
                                     sizeof(serializedBytes)};
  EXPECT_EQ(nullptr, PK11_HPKE_ImportContext(&serializedContext, nullptr));
}

}  // namespace nss_test
