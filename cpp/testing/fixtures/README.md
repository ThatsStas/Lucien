---
session: Lucien C++ backend port
session_id: ses_e4909094affekvmMDoy40CAqh0
tag: lucien, cpp-port, config-fixture
---

# Fixtures: mirrors of repo-root files the C++ tests consume

`config.example.toml` here mirrors `/config.example.toml` at the repository
root. The mirror exists because the Bazel workspace root is `cpp/` and data
dependencies cannot reach outside it; the Go suite's `TestExampleConfigIsValid`
pins the original against the Go loader, and the C++
`//config:config_test` pins this mirror against the C++ loader.

SYNC DUTY: any edit to the repo-root `config.example.toml` must be copied
here in the same commit. Phase 6 acceptance re-verifies the two files are
byte-identical (`diff` exit status) before the Go tree is retired.
