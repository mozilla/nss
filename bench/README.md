# NSS benchmarks

Benchmarks of the code paths that dominate NSS's cost in TLS clients and
servers. They use [Google Benchmark](https://github.com/google/benchmark),
through [CodSpeed's compatible fork](https://github.com/CodSpeedHQ/codspeed-cpp),
and link against a regular NSS build.

- `crypto_bench.cc`: primitives through the public PK11 API: SHA-256/384,
  HMAC-SHA256, AES-128-GCM and ChaCha20-Poly1305 encryption, X25519/P-256/P-384
  key generation and ECDH, ML-KEM-768, and RSA-2048-PSS, ECDSA P-256/P-384 and
  Ed25519 signing and verification.
- `ssl_bench.cc`: full TLS 1.3 handshakes between a client and a server in the
  same process (ECDSA or RSA certificate; X25519, P-256 or X25519MLKEM768 key
  exchange), and application data transfer over an established connection.

## Running

Build requirements are those of NSS (gyp, ninja, NSPR in `../nspr`) plus CMake
and a C++17 compiler. CMake downloads the benchmark library.

    ./mach bench build     # or: bench/bench.sh build
    ./mach bench run       # or: bench/bench.sh run

`build` builds NSS optimized with debug info into `$DIST` (default `../dist`),
then the benchmarks into `out/bench`. Arguments after `run` go to every
benchmark binary, for example `--benchmark_filter=Tls13`.

## CodSpeed

`.github/workflows/codspeed.yml` runs the benchmarks with
[CodSpeed](https://codspeed.io/) in CPU simulation, which counts the work done
on a simulated CPU, so that results do not depend on the CI machine. Results
are at <https://app.codspeed.io/mozilla/nss>.

To measure locally the same way, install the
[CodSpeed CLI](https://codspeed.io/docs/cli) and run:

    bench/bench.sh build simulation
    codspeed run -m simulation -- bench/bench.sh run
