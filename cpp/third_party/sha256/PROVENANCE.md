# sha256 vendor provenance

Upstream: https://github.com/okdshin/PicoSHA2 (MIT, header-only).
Vendored file: picosha2.h at upstream commit
161cb3fc4170fa7a3eca9e582cebd27cc4d1fe29 (2025-05-04), fetched 2026-12-06.
License: MIT, see LICENSE (verbatim upstream copy).

Selection rationale (surveyed 2026-12-06, plan phase 2): most battle-tested
of the candidate set (maintained since 2014). Alternatives weighed:
BareRose/lonesha256 (CC0, single function, fewest eyes),
martynafford/sha-2 (LE-only, educational disclaimer), LekKit/sha256
(C-first), imahjoub (BSL-1.0). The correctness backstop is the
differential test against the Go oracle (crypto/sha256 via go1.27.4),
not the vendor's reputation.

Integration notes: the vendored header is compiled only inside
sha256.cc (the facade translation unit), so any -Werror friction stays
contained. API quirk of the vendored code: the three-argument hash256
takes the output CONTAINER by reference, not an output iterator;
bytes_to_hex_string takes iterators. The facade (sha256.h) hides both.

Consumers: cpp/store (ContentHash, slice 2.2) and later cpp/app (phase-4
auth token compare; the constant-time compare stays hand-written per plan
line 134 and lands with the api slice).
