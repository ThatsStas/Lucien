---
session: Lucien C++ backend port
session_id: ses_e4909094affekvmMDoy40CAqh0
tag: lucien, cpp-port, fixtures
---

# Fixtures: test-local copies and test data

`config.example.toml` here mirrors `/config.example.toml` at the repository
root. The mirror predates the workspace-root promotion (2026-12-09): it
exists because Bazel data dependencies once could not reach outside the
`cpp/` workspace. The mirror is now optional but kept, and
`//config:config_test` pins it against the C++ loader.

SYNC DUTY: any edit to the repo-root `config.example.toml` must be copied
here in the same commit while the mirror exists.

`sample.m4a` is the audio fixture the acceptance walkthrough uploads
(`testing/acceptance.sh`); it is consumed from the filesystem, not as a
Bazel data dependency. It originally came from the retired Go suite's
`tests/fixtures/`.
