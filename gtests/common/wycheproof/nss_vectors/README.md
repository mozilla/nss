# NSS test vectors in Wycheproof format

The JSON files in this directory use the
[Project Wycheproof](https://github.com/C2SP/wycheproof) format, but they are
not copies of upstream files. They are kept apart from `../source_vectors`,
which holds only unmodified upstream vectors. The gtests read them at runtime
with `JsonReader` (`gtests/common/json_reader.h`); nothing is generated from
them.

`WycheproofHeader(name, ..., "nss_vectors")` opens `<name>_test.json` from this
directory, relative to the `-s <source>/gtests/<binary>` argument given to the
gtest binary. Without `-s` these tests fail with "error opening vectors".

## Provenance

The HPKE files are machine generated, with an independent Python reference
validated against `draft-ietf-hpke-pq` and the CFRG MLKEM768+X25519 vectors.
The generator is not part of this repository.

The `cfrg-*` and `lamps-*` files hold known answers transcribed from
specifications. The LAMPS file omits the certificate and PKCS #8 encodings of
the source vector.

| Files | Source | Read by |
| --- | --- | --- |
| `hpke_mlkem768_x25519_{decrypt,encap,sequence}` | generated | `pk11_gtest/pk11_hpke_unittest.cc` |
| `cfrg-mlkem768-x25519` | `draft-irtf-cfrg-concrete-hybrid-kems-03`, Appendix A.2 | `pk11_gtest/pk11_compkem_unittest.cc` |
| `lamps-mlkem768-x25519` | `draft-ietf-lamps-pq-composite-kem-24`, Appendix G | `pk11_gtest/pk11_compkem_unittest.cc` |

File names in the table omit the `_test.json` suffix.

## Updating

1. Copy the new files over the old ones here and `hg add` any new names.

2. Build and run the gtest that reads them. The readers check the `schema`
   name and fail on group or test fields they don't recognize, so a format
   change shows up as a test failure rather than being silently misread.

3. Investigate any new test failures. Each is a bug in NSS, a case NSS
   deliberately handles differently (handle it via the case's `flags`), or a
   mistake in the vector or the test.

4. Update the table above in the same change.

If upstream Wycheproof publishes equivalent vectors, move to those: put them in
`../source_vectors`, record them in its README, and delete the files here.
