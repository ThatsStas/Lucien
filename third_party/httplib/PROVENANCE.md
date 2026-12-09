# Vendored dependency: cpp-httplib 0.67.0

## What and why

cpp-httplib is the HTTP server/client library the C++ port uses for the
API layer (DESIGN.md 5), playing the role net/http plays in the Go
backend. Version 0.67.0 is the newest published release (CVE-patched).

## Sourcing ruling (disclosed deviation from the plan's bzlmod line)

The plan says dependencies come through bzlmod. The BCR module for
cpp-httplib (module `cpp-httplib`, version 0.67.0) exposes a `:httplib`
target that compiles every consumer with
CPPHTTPLIB_OPENSSL_SUPPORT + CPPHTTPLIB_ZLIB_SUPPORT and links
boringssl + zlib. The service is plaintext (TLS would be a config
change, not a library requirement), so the bare single header is the
honest capability surface. Ruling: vendor the bare header instead of
taking the BCR module. The vendor BUILD.bazel is deliberately bare
(hdrs + includes, no defines, no deps); consumers define any
compile-time knobs on their own targets.

## Integrity

Acquired 2026-12-08 from the GitHub tag tarball:

    https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.67.0.tar.gz

    tarball sha256: be711ddaf7a3655d8f23aa5655709250b24d247aedd4b2629989d18b6164e5be
    httplib.h sha256: 3ec770608b295d12bf7bb6cca47f4b8249f6e15261e2587ba0b288f4bfc397ce
    LICENSE sha256:  4b45cbe16d7b71b89ae6127e26e0d90a029198ca5e958ad8e3d0b8bbed364d8b

httplib.h is 24,565 lines, version macro "0.67.0". The files are
byte-identical to the tarball contents (copied directly, no edits);
acquisition verified the tarball and both extracted files against the
sums above with sha256 before placement.

## License

MIT, see LICENSE (copyright Yuji Hirose). Redistribution permitted
under the MIT terms; the copyright notice travels with the header.
