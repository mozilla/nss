/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

// Benchmarks of libssl: full TLS 1.3 handshakes and application data
// transfer between a client and a server in the same process, connected by an
// in-memory transport.

#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <utility>
#include <vector>

#include "cert.h"
#include "cryptohi.h"
#include "dummy_io.h"
#include "keyhi.h"
#include "nss.h"
#include "nss_scoped_ptrs.h"
#include "pk11pub.h"
#include "prerror.h"
#include "secder.h"
#include "secerr.h"
#include "secoid.h"
#include "ssl.h"
#include "sslerr.h"
#include "sslproto.h"

static void Check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "%s failed: %s\n", what, PORT_ErrorToName(PORT_GetError()));
    abort();
  }
}

// One direction of the transport is a byte queue: writes on one end append to
// the peer's queue, reads drain the local one.
class MemoryPipeEnd : public DummyIOLayerMethods {
 public:
  void SetPeer(MemoryPipeEnd* peer) { peer_ = peer; }

  int32_t Read(PRFileDesc* f, void* buf, int32_t length) override {
    if (input_.empty()) {
      PR_SetError(PR_WOULD_BLOCK_ERROR, 0);
      return -1;
    }
    int32_t n = std::min<int32_t>(length, input_.size());
    std::copy(input_.begin(), input_.begin() + n, static_cast<uint8_t*>(buf));
    input_.erase(input_.begin(), input_.begin() + n);
    return n;
  }

  int32_t Recv(PRFileDesc* f, void* buf, int32_t buflen, int32_t flags,
               PRIntervalTime to) override {
    return Read(f, buf, buflen);
  }

  int32_t Write(PRFileDesc* f, const void* buf, int32_t length) override {
    const uint8_t* bytes = static_cast<const uint8_t*>(buf);
    peer_->input_.insert(peer_->input_.end(), bytes, bytes + length);
    return length;
  }

  int32_t Send(PRFileDesc* f, const void* buf, int32_t amount, int32_t flags,
               PRIntervalTime to) override {
    return Write(f, buf, amount);
  }

  void Clear() { input_.clear(); }

 private:
  MemoryPipeEnd* peer_ = nullptr;
  std::deque<uint8_t> input_;
};

struct ServerIdentity {
  ScopedCERTCertificate cert;
  ScopedSECKEYPrivateKey key;
};

// Creates a self-signed certificate in memory, so that the benchmark needs no
// certificate database.
static ServerIdentity MakeServerIdentity(KeyType type) {
  ScopedPK11SlotInfo slot(PK11_GetInternalSlot());
  SECKEYPublicKey* pubRaw = nullptr;
  SECKEYPrivateKey* privRaw = nullptr;
  if (type == rsaKey) {
    PK11RSAGenParams params = {2048, 65537};
    privRaw =
        PK11_GenerateKeyPair(slot.get(), CKM_RSA_PKCS_KEY_PAIR_GEN, &params,
                             &pubRaw, PR_FALSE, PR_FALSE, nullptr);
  } else {
    SECOidData* curve = SECOID_FindOIDByTag(SEC_OID_SECG_EC_SECP256R1);
    std::vector<uint8_t> der = {SEC_ASN1_OBJECT_ID,
                                static_cast<uint8_t>(curve->oid.len)};
    der.insert(der.end(), curve->oid.data, curve->oid.data + curve->oid.len);
    SECKEYECParams params = {siBuffer, der.data(),
                             static_cast<unsigned int>(der.size())};
    privRaw = PK11_GenerateKeyPair(slot.get(), CKM_EC_KEY_PAIR_GEN, &params,
                                   &pubRaw, PR_FALSE, PR_FALSE, nullptr);
  }
  Check(privRaw && pubRaw, "PK11_GenerateKeyPair");
  ScopedSECKEYPublicKey pub(pubRaw);
  ScopedSECKEYPrivateKey priv(privRaw);

  ScopedCERTName name(CERT_AsciiToName(
      type == rsaKey ? "CN=rsa.server.example" : "CN=ec.server.example"));
  ScopedCERTSubjectPublicKeyInfo spki(
      SECKEY_CreateSubjectPublicKeyInfo(pub.get()));
  ScopedCERTCertificateRequest req(
      CERT_CreateCertificateRequest(name.get(), spki.get(), nullptr));
  PRTime now = PR_Now();
  const PRTime day = PRTime(PR_USEC_PER_SEC) * 60 * 60 * 24;
  ScopedCERTValidity validity(CERT_CreateValidity(now - day, now + 365 * day));
  Check(name && spki && req && validity, "certificate request");
  ScopedCERTCertificate tbs(CERT_CreateCertificate(
      type == rsaKey ? 1 : 2, name.get(), validity.get(), req.get()));
  Check(!!tbs, "CERT_CreateCertificate");

  PLArenaPool* arena = tbs->arena;
  Check(SEC_ASN1EncodeInteger(arena, &tbs->version,
                              SEC_CERTIFICATE_VERSION_3) != nullptr,
        "SEC_ASN1EncodeInteger");
  SECOidTag sigAlg =
      SEC_GetSignatureAlgorithmOidTag(priv->keyType, SEC_OID_SHA256);
  Check(SECOID_SetAlgorithmID(arena, &tbs->signature, sigAlg, nullptr) ==
            SECSuccess,
        "SECOID_SetAlgorithmID");
  SECItem tbsDer = {siBuffer, nullptr, 0};
  Check(SEC_ASN1EncodeItem(arena, &tbsDer, tbs.get(),
                           SEC_ASN1_GET(CERT_CertificateTemplate)) != nullptr,
        "SEC_ASN1EncodeItem");
  SECItem signedDer = {siBuffer, nullptr, 0};
  Check(SEC_DerSignData(arena, &signedDer, tbsDer.data, tbsDer.len, priv.get(),
                        sigAlg) == SECSuccess,
        "SEC_DerSignData");

  ScopedCERTCertificate cert(CERT_NewTempCertificate(
      CERT_GetDefaultCertDB(), &signedDer, nullptr, PR_FALSE, PR_TRUE));
  Check(!!cert, "CERT_NewTempCertificate");
  return {std::move(cert), std::move(priv)};
}

static ServerIdentity* GetServerIdentity(KeyType type) {
  static ServerIdentity* rsa = nullptr;
  static ServerIdentity* ec = nullptr;
  ServerIdentity** slot = type == rsaKey ? &rsa : &ec;
  if (!*slot) {
    *slot = new ServerIdentity(MakeServerIdentity(type));
  }
  return *slot;
}

static SECStatus AcceptAnyCertificate(void* arg, PRFileDesc* fd,
                                      PRBool checkSig, PRBool isServer) {
  return SECSuccess;
}

static PRDescIdentity PipeIdentity() {
  static PRDescIdentity id = PR_GetUniqueIdentity("nss_bench_pipe");
  return id;
}

// A client and a server connected by a MemoryPipeEnd pair. Session caching is
// off on both sides, so every handshake is a full handshake.
class Connection {
 public:
  Connection(ServerIdentity* identity, SSLNamedGroup group) : group_(group) {
    client_end_.SetPeer(&server_end_);
    server_end_.SetPeer(&client_end_);

    client_ = ImportSsl(&client_end_);
    server_ = ImportSsl(&server_end_);

    Check(SSL_NamedGroupConfig(client_.get(), &group, 1) == SECSuccess &&
              SSL_NamedGroupConfig(server_.get(), &group, 1) == SECSuccess,
          "SSL_NamedGroupConfig");
    Check(SSL_AuthCertificateHook(client_.get(), AcceptAnyCertificate,
                                  nullptr) == SECSuccess,
          "SSL_AuthCertificateHook");
    Check(SSL_SetURL(client_.get(), "server.example") == SECSuccess,
          "SSL_SetURL");
    Check(SSL_ConfigServerCert(server_.get(), identity->cert.get(),
                               identity->key.get(), nullptr, 0) == SECSuccess,
          "SSL_ConfigServerCert");
    Check(SSL_ResetHandshake(client_.get(), PR_FALSE) == SECSuccess &&
              SSL_ResetHandshake(server_.get(), PR_TRUE) == SECSuccess,
          "SSL_ResetHandshake");
  }

  void Handshake() {
    bool clientDone = false;
    bool serverDone = false;
    for (int round = 0; round < 10 && !(clientDone && serverDone); ++round) {
      clientDone = clientDone || Step(client_.get());
      serverDone = serverDone || Step(server_.get());
    }
    Check(clientDone && serverDone, "handshake");
    SSLChannelInfo info;
    Check(
        SSL_GetChannelInfo(client_.get(), &info, sizeof(info)) == SECSuccess &&
            info.keaGroup == group_,
        "negotiated group");
  }

  // Sends |data| from the client and reads it all on the server.
  void Transfer(const std::vector<uint8_t>& data, std::vector<uint8_t>* buf) {
    Check(PR_Write(client_.get(), data.data(), data.size()) ==
              static_cast<int32_t>(data.size()),
          "PR_Write");
    size_t received = 0;
    while (received < data.size()) {
      int32_t n = PR_Read(server_.get(), buf->data(), buf->size());
      Check(n > 0, "PR_Read");
      received += n;
    }
  }

 private:
  static ScopedPRFileDesc ImportSsl(MemoryPipeEnd* end) {
    ScopedPRFileDesc base = DummyIOLayerMethods::CreateFD(PipeIdentity(), end);
    PRFileDesc* ssl = SSL_ImportFD(nullptr, base.get());
    Check(ssl != nullptr, "SSL_ImportFD");
    base.release();
    Check(SSL_OptionSet(ssl, SSL_NO_CACHE, PR_TRUE) == SECSuccess,
          "SSL_OptionSet");
    SSLVersionRange tls13 = {SSL_LIBRARY_VERSION_TLS_1_3,
                             SSL_LIBRARY_VERSION_TLS_1_3};
    Check(SSL_VersionRangeSet(ssl, &tls13) == SECSuccess,
          "SSL_VersionRangeSet");
    return ScopedPRFileDesc(ssl);
  }

  static bool Step(PRFileDesc* fd) {
    if (SSL_ForceHandshake(fd) == SECSuccess) {
      return true;
    }
    Check(PR_GetError() == PR_WOULD_BLOCK_ERROR, "SSL_ForceHandshake");
    return false;
  }

  // The pipe ends must outlive the SSL sockets that use them.
  MemoryPipeEnd client_end_;
  MemoryPipeEnd server_end_;
  ScopedPRFileDesc client_;
  ScopedPRFileDesc server_;
  SSLNamedGroup group_;
};

static void BM_Tls13Handshake(benchmark::State& state, KeyType certType,
                              SSLNamedGroup group) {
  ServerIdentity* identity = GetServerIdentity(certType);
  for (auto _ : state) {
    Connection conn(identity, group);
    conn.Handshake();
    benchmark::ClobberMemory();
  }
}
BENCHMARK_CAPTURE(BM_Tls13Handshake, ECDSA_P256_X25519, ecKey,
                  ssl_grp_ec_curve25519);
BENCHMARK_CAPTURE(BM_Tls13Handshake, ECDSA_P256_X25519MLKEM768, ecKey,
                  ssl_grp_kem_mlkem768x25519);
BENCHMARK_CAPTURE(BM_Tls13Handshake, ECDSA_P256_P256, ecKey,
                  ssl_grp_ec_secp256r1);
BENCHMARK_CAPTURE(BM_Tls13Handshake, RSA2048_X25519, rsaKey,
                  ssl_grp_ec_curve25519);

// Application data over an established TLS_AES_128_GCM_SHA256 connection.
static void BM_Tls13Transfer(benchmark::State& state) {
  Connection conn(GetServerIdentity(ecKey), ssl_grp_ec_curve25519);
  conn.Handshake();
  std::vector<uint8_t> data(state.range(0), 0x5a);
  std::vector<uint8_t> buf(16384);
  for (auto _ : state) {
    conn.Transfer(data, &buf);
    benchmark::ClobberMemory();
  }
  state.SetBytesProcessed(state.iterations() * data.size());
}
BENCHMARK(BM_Tls13Transfer)->Arg(1024)->Arg(65536);

int main(int argc, char** argv) {
  if (NSS_NoDB_Init(nullptr) != SECSuccess ||
      NSS_SetDomesticPolicy() != SECSuccess ||
      SSL_ConfigServerSessionIDCache(16, 0, 0, nullptr) != SECSuccess) {
    fprintf(stderr, "NSS initialization failed: %s\n",
            PORT_ErrorToName(PORT_GetError()));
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
