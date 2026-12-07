/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

// Benchmarks of the cryptographic primitives that TLS and certificate
// verification use, through the public PK11 API (pk11wrap -> softoken ->
// freebl).

#include <benchmark/benchmark.h>

#include <cstdio>
#include <cstdlib>
#include <vector>

#include "cert.h"
#include "keyhi.h"
#include "nss.h"
#include "nss_scoped_ptrs.h"
#include "pk11pub.h"
#include "prerror.h"
#include "secerr.h"
#include "secoid.h"

static void Check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "%s failed: %s\n", what, PORT_ErrorToName(PORT_GetError()));
    abort();
  }
}

static std::vector<uint8_t> Pattern(size_t len) {
  std::vector<uint8_t> v(len);
  for (size_t i = 0; i < len; ++i) {
    v[i] = static_cast<uint8_t>(i * 31 + 7);
  }
  return v;
}

struct KeyPair {
  ScopedSECKEYPublicKey pub;
  ScopedSECKEYPrivateKey priv;
};

static KeyPair GenerateKeyPair(CK_MECHANISM_TYPE mech, void* params) {
  ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
  SECKEYPublicKey* pub = nullptr;
  SECKEYPrivateKey* priv = PK11_GenerateKeyPair(slot.get(), mech, params, &pub,
                                                PR_FALSE, PR_FALSE, nullptr);
  Check(priv && pub, "PK11_GenerateKeyPair");
  return {ScopedSECKEYPublicKey(pub), ScopedSECKEYPrivateKey(priv)};
}

class EcParams {
 public:
  explicit EcParams(SECOidTag curve) {
    SECOidData* oid = SECOID_FindOIDByTag(curve);
    Check(oid != nullptr, "SECOID_FindOIDByTag");
    der_ = {SEC_ASN1_OBJECT_ID, static_cast<uint8_t>(oid->oid.len)};
    der_.insert(der_.end(), oid->oid.data, oid->oid.data + oid->oid.len);
    item_ = {siBuffer, der_.data(), static_cast<unsigned int>(der_.size())};
  }
  SECKEYECParams* get() { return &item_; }

 private:
  std::vector<uint8_t> der_;
  SECKEYECParams item_;
};

static CK_MECHANISM_TYPE EcKeyGenMech(SECOidTag curve) {
  switch (curve) {
    case SEC_OID_X25519:
      return CKM_EC_MONTGOMERY_KEY_PAIR_GEN;
    case SEC_OID_ED25519_PUBLIC_KEY:
      return CKM_EC_EDWARDS_KEY_PAIR_GEN;
    default:
      return CKM_EC_KEY_PAIR_GEN;
  }
}

static KeyPair GenerateEcKeyPair(SECOidTag curve) {
  EcParams params(curve);
  return GenerateKeyPair(EcKeyGenMech(curve), params.get());
}

static ScopedPK11SymKey ImportKey(CK_MECHANISM_TYPE mech,
                                  CK_ATTRIBUTE_TYPE operation, size_t len) {
  ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
  std::vector<uint8_t> raw = Pattern(len);
  SECItem item = {siBuffer, raw.data(), static_cast<unsigned int>(raw.size())};
  ScopedPK11SymKey key(PK11_ImportSymKey(slot.get(), mech, PK11_OriginUnwrap,
                                         operation, &item, nullptr));
  Check(!!key, "PK11_ImportSymKey");
  return key;
}

// Hashing (PK11_HashBuf), as used for TLS transcripts and signatures.

static void BM_Hash(benchmark::State& state, SECOidTag alg) {
  std::vector<uint8_t> in = Pattern(state.range(0));
  uint8_t out[HASH_LENGTH_MAX];
  for (auto _ : state) {
    Check(PK11_HashBuf(alg, out, in.data(), in.size()) == SECSuccess,
          "PK11_HashBuf");
    benchmark::DoNotOptimize(out);
    benchmark::ClobberMemory();
  }
  state.SetBytesProcessed(state.iterations() * in.size());
}
BENCHMARK_CAPTURE(BM_Hash, SHA256, SEC_OID_SHA256)->Arg(64)->Arg(16384);
BENCHMARK_CAPTURE(BM_Hash, SHA384, SEC_OID_SHA384)->Arg(64)->Arg(16384);

static void BM_HmacSha256(benchmark::State& state) {
  ScopedPK11SymKey key = ImportKey(CKM_SHA256_HMAC, CKA_SIGN, 32);
  std::vector<uint8_t> in = Pattern(state.range(0));
  SECItem noParams = {siBuffer, nullptr, 0};
  uint8_t out[SHA256_LENGTH];
  for (auto _ : state) {
    ScopedPK11Context ctx(PK11_CreateContextBySymKey(CKM_SHA256_HMAC, CKA_SIGN,
                                                     key.get(), &noParams));
    Check(!!ctx, "PK11_CreateContextBySymKey");
    unsigned int outLen = 0;
    Check(PK11_DigestBegin(ctx.get()) == SECSuccess &&
              PK11_DigestOp(ctx.get(), in.data(), in.size()) == SECSuccess &&
              PK11_DigestFinal(ctx.get(), out, &outLen, sizeof(out)) ==
                  SECSuccess,
          "HMAC");
    benchmark::DoNotOptimize(out);
    benchmark::ClobberMemory();
  }
  state.SetBytesProcessed(state.iterations() * in.size());
}
BENCHMARK(BM_HmacSha256)->Arg(64)->Arg(1024);

// AEAD encryption of one TLS record worth of data (PK11_Encrypt).

static void RunAead(benchmark::State& state, PK11SymKey* key,
                    CK_MECHANISM_TYPE mech, SECItem* params) {
  std::vector<uint8_t> in = Pattern(state.range(0));
  std::vector<uint8_t> out(in.size() + 16);
  for (auto _ : state) {
    unsigned int outLen = 0;
    Check(PK11_Encrypt(key, mech, params, out.data(), &outLen, out.size(),
                       in.data(), in.size()) == SECSuccess,
          "PK11_Encrypt");
    benchmark::DoNotOptimize(out.data());
    benchmark::ClobberMemory();
  }
  state.SetBytesProcessed(state.iterations() * in.size());
}

static void BM_Aes128GcmEncrypt(benchmark::State& state) {
  ScopedPK11SymKey key = ImportKey(CKM_AES_GCM, CKA_ENCRYPT, 16);
  uint8_t iv[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  uint8_t aad[13] = {0};
  CK_GCM_PARAMS_V3 gcm = {iv,  sizeof(iv),  sizeof(iv) * 8,
                          aad, sizeof(aad), 128};
  SECItem params = {siBuffer, reinterpret_cast<unsigned char*>(&gcm),
                    sizeof(gcm)};
  RunAead(state, key.get(), CKM_AES_GCM, &params);
}
BENCHMARK(BM_Aes128GcmEncrypt)->Arg(64)->Arg(16384);

static void BM_ChaCha20Poly1305Encrypt(benchmark::State& state) {
  ScopedPK11SymKey key = ImportKey(CKM_CHACHA20_POLY1305, CKA_ENCRYPT, 32);
  uint8_t nonce[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  uint8_t aad[13] = {0};
  CK_SALSA20_CHACHA20_POLY1305_PARAMS chacha = {nonce, sizeof(nonce), aad,
                                                sizeof(aad)};
  SECItem params = {siBuffer, reinterpret_cast<unsigned char*>(&chacha),
                    sizeof(chacha)};
  RunAead(state, key.get(), CKM_CHACHA20_POLY1305, &params);
}
BENCHMARK(BM_ChaCha20Poly1305Encrypt)->Arg(64)->Arg(16384);

// Key exchange: ephemeral key generation and ECDH, as in a TLS handshake.

static void BM_EcKeyGen(benchmark::State& state, SECOidTag curve) {
  EcParams params(curve);
  CK_MECHANISM_TYPE mech = EcKeyGenMech(curve);
  for (auto _ : state) {
    KeyPair kp = GenerateKeyPair(mech, params.get());
    benchmark::DoNotOptimize(kp.priv.get());
  }
}
BENCHMARK_CAPTURE(BM_EcKeyGen, X25519, SEC_OID_X25519);
BENCHMARK_CAPTURE(BM_EcKeyGen, P256, SEC_OID_SECG_EC_SECP256R1);
BENCHMARK_CAPTURE(BM_EcKeyGen, P384, SEC_OID_SECG_EC_SECP384R1);

static void BM_Ecdh(benchmark::State& state, SECOidTag curve) {
  KeyPair local = GenerateEcKeyPair(curve);
  KeyPair remote = GenerateEcKeyPair(curve);
  for (auto _ : state) {
    ScopedPK11SymKey secret(PK11_PubDeriveWithKDF(
        local.priv.get(), remote.pub.get(), PR_FALSE, nullptr, nullptr,
        CKM_ECDH1_DERIVE, CKM_HKDF_DERIVE, CKA_DERIVE, 0, CKD_NULL, nullptr,
        nullptr));
    Check(!!secret, "PK11_PubDeriveWithKDF");
    benchmark::DoNotOptimize(secret.get());
  }
}
BENCHMARK_CAPTURE(BM_Ecdh, X25519, SEC_OID_X25519);
BENCHMARK_CAPTURE(BM_Ecdh, P256, SEC_OID_SECG_EC_SECP256R1);
BENCHMARK_CAPTURE(BM_Ecdh, P384, SEC_OID_SECG_EC_SECP384R1);

// ML-KEM-768, the post-quantum half of the X25519MLKEM768 TLS group.

const PK11AttrFlags kKemAttrs =
    PK11_ATTR_SESSION | PK11_ATTR_INSENSITIVE | PK11_ATTR_PUBLIC;

static KeyPair GenerateMlKem768() {
  CK_ML_KEM_PARAMETER_SET_TYPE paramSet = CKP_ML_KEM_768;
  return GenerateKeyPair(CKM_ML_KEM_KEY_PAIR_GEN, &paramSet);
}

static void BM_MlKem768KeyGen(benchmark::State& state) {
  for (auto _ : state) {
    KeyPair kp = GenerateMlKem768();
    benchmark::DoNotOptimize(kp.priv.get());
  }
}
BENCHMARK(BM_MlKem768KeyGen);

static void BM_MlKem768Encapsulate(benchmark::State& state) {
  KeyPair kp = GenerateMlKem768();
  for (auto _ : state) {
    PK11SymKey* secret = nullptr;
    SECItem* ciphertext = nullptr;
    Check(PK11_Encapsulate(kp.pub.get(), CKM_HKDF_DERIVE, kKemAttrs, CKF_DERIVE,
                           &secret, &ciphertext) == SECSuccess,
          "PK11_Encapsulate");
    benchmark::DoNotOptimize(secret);
    PK11_FreeSymKey(secret);
    SECITEM_FreeItem(ciphertext, PR_TRUE);
  }
}
BENCHMARK(BM_MlKem768Encapsulate);

static void BM_MlKem768Decapsulate(benchmark::State& state) {
  KeyPair kp = GenerateMlKem768();
  PK11SymKey* secret = nullptr;
  SECItem* rawCiphertext = nullptr;
  Check(PK11_Encapsulate(kp.pub.get(), CKM_HKDF_DERIVE, kKemAttrs, CKF_DERIVE,
                         &secret, &rawCiphertext) == SECSuccess,
        "PK11_Encapsulate");
  PK11_FreeSymKey(secret);
  ScopedSECItem ciphertext(rawCiphertext);
  for (auto _ : state) {
    PK11SymKey* out = nullptr;
    Check(PK11_Decapsulate(kp.priv.get(), ciphertext.get(), CKM_HKDF_DERIVE,
                           kKemAttrs, CKF_DERIVE, &out) == SECSuccess,
          "PK11_Decapsulate");
    benchmark::DoNotOptimize(out);
    PK11_FreeSymKey(out);
  }
}
BENCHMARK(BM_MlKem768Decapsulate);

// Signatures: what a TLS server signs and what a client verifies for the
// handshake and the certificate chain.

struct SignatureCase {
  KeyPair keys;
  CK_MECHANISM_TYPE mech;
  CK_RSA_PKCS_PSS_PARAMS pss;
  SECItem params;
  std::vector<uint8_t> digest;
  std::vector<uint8_t> sig;
};

enum SigAlg { kRsa2048Pss, kEcdsaP256, kEcdsaP384, kEd25519, kNumSigAlgs };

// Keys are generated on first use and shared by the sign and verify
// benchmarks of an algorithm.
static SignatureCase* GetSignatureCase(SigAlg alg) {
  static SignatureCase* cases[kNumSigAlgs] = {};
  if (cases[alg]) {
    return cases[alg];
  }

  SignatureCase* c = new SignatureCase();
  c->params = {siBuffer, nullptr, 0};
  switch (alg) {
    case kRsa2048Pss: {
      PK11RSAGenParams rsaParams = {2048, 65537};
      c->keys = GenerateKeyPair(CKM_RSA_PKCS_KEY_PAIR_GEN, &rsaParams);
      c->mech = CKM_RSA_PKCS_PSS;
      c->pss = {CKM_SHA256, CKG_MGF1_SHA256, SHA256_LENGTH};
      c->params = {siBuffer, reinterpret_cast<unsigned char*>(&c->pss),
                   sizeof(c->pss)};
      c->digest = Pattern(SHA256_LENGTH);
      break;
    }
    case kEcdsaP256:
      c->keys = GenerateEcKeyPair(SEC_OID_SECG_EC_SECP256R1);
      c->mech = CKM_ECDSA;
      c->digest = Pattern(SHA256_LENGTH);
      break;
    case kEcdsaP384:
      c->keys = GenerateEcKeyPair(SEC_OID_SECG_EC_SECP384R1);
      c->mech = CKM_ECDSA;
      c->digest = Pattern(SHA384_LENGTH);
      break;
    default:
      c->keys = GenerateEcKeyPair(SEC_OID_ED25519_PUBLIC_KEY);
      c->mech = CKM_EDDSA;
      c->digest = Pattern(64);
      break;
  }
  c->sig.resize(PK11_SignatureLen(c->keys.priv.get()));
  SECItem sig = {siBuffer, c->sig.data(),
                 static_cast<unsigned int>(c->sig.size())};
  SECItem digest = {siBuffer, c->digest.data(),
                    static_cast<unsigned int>(c->digest.size())};
  Check(PK11_SignWithMechanism(c->keys.priv.get(), c->mech, &c->params, &sig,
                               &digest) == SECSuccess,
        "PK11_SignWithMechanism");
  c->sig.resize(sig.len);
  cases[alg] = c;
  return c;
}

static void BM_Sign(benchmark::State& state, SigAlg alg) {
  SignatureCase* c = GetSignatureCase(alg);
  std::vector<uint8_t> out(c->sig.size());
  SECItem digest = {siBuffer, c->digest.data(),
                    static_cast<unsigned int>(c->digest.size())};
  for (auto _ : state) {
    SECItem sig = {siBuffer, out.data(), static_cast<unsigned int>(out.size())};
    Check(PK11_SignWithMechanism(c->keys.priv.get(), c->mech, &c->params, &sig,
                                 &digest) == SECSuccess,
          "PK11_SignWithMechanism");
    benchmark::DoNotOptimize(out.data());
    benchmark::ClobberMemory();
  }
}

static void BM_Verify(benchmark::State& state, SigAlg alg) {
  SignatureCase* c = GetSignatureCase(alg);
  SECItem sig = {siBuffer, c->sig.data(),
                 static_cast<unsigned int>(c->sig.size())};
  SECItem digest = {siBuffer, c->digest.data(),
                    static_cast<unsigned int>(c->digest.size())};
  for (auto _ : state) {
    SECStatus rv = PK11_VerifyWithMechanism(c->keys.pub.get(), c->mech,
                                            &c->params, &sig, &digest, nullptr);
    Check(rv == SECSuccess, "PK11_VerifyWithMechanism");
    benchmark::DoNotOptimize(rv);
  }
}

BENCHMARK_CAPTURE(BM_Sign, RSA2048_PSS, kRsa2048Pss);
BENCHMARK_CAPTURE(BM_Verify, RSA2048_PSS, kRsa2048Pss);
BENCHMARK_CAPTURE(BM_Sign, ECDSA_P256, kEcdsaP256);
BENCHMARK_CAPTURE(BM_Verify, ECDSA_P256, kEcdsaP256);
BENCHMARK_CAPTURE(BM_Sign, ECDSA_P384, kEcdsaP384);
BENCHMARK_CAPTURE(BM_Verify, ECDSA_P384, kEcdsaP384);
BENCHMARK_CAPTURE(BM_Sign, Ed25519, kEd25519);
BENCHMARK_CAPTURE(BM_Verify, Ed25519, kEd25519);

int main(int argc, char** argv) {
  if (NSS_NoDB_Init(nullptr) != SECSuccess) {
    fprintf(stderr, "NSS_NoDB_Init failed\n");
    return 1;
  }
  benchmark::Initialize(&argc, argv);
  if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
    return 1;
  }
  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  return 0;
}
