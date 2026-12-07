// Git is the production VCS (git.go): every content mutation is one
// commit in the notes repository (DESIGN.md 10). Claims and retry
// bookkeeping are never committed by the store; they ride along into
// the next content commit. Failures log ERROR with the git output —
// a repo that cannot commit is an operator event, a no-op commit is
// not (it stays at debug).

#ifndef LUCIEN_STORE_GIT_H
#define LUCIEN_STORE_GIT_H

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "log/log.h"
#include "store/errors.h"
#include "store/store.h"

namespace lucien::store {

class Git final : public Vcs {
  public:
    // logger nullptr -> log::Default() (git.go's nil -> slog.Default()).
    Git(std::filesystem::path dir,
        std::shared_ptr<log::Logger> logger = nullptr);

    // Creates the repository (branch main) if notes_dir is not one yet;
    // the backend owns its notes directory (flagged design gap in the
    // Go DoD report: DESIGN.md never says who runs git init). Creation
    // is INFO (a boot-time fact), failure ERROR: without a repo nothing
    // the backend does is durable in history.
    std::expected<void, StoreError> Init() override;

    // Stages exactly the given note-relative paths (deletions included,
    // via add -A) and commits. When staging produced no change the
    // commit is SKIPPED: history is content history (DESIGN.md 10).
    std::expected<void, StoreError> CommitPaths(
        const std::vector<std::string>& paths,
        const std::string& message) override;

  private:
    // Runs "git -C dir_ args..." capturing the combined output. The
    // error text mirrors Go's "git <args>: <err>: <trimmed output>"
    // (git.go:83-84) on EVERY failure path, infrastructure failures
    // (pipe, fork, drain read) included; their inner text is the
    // flattened errno reason. Success logs the debug "git command"
    // line with the duration.
    std::expected<void, StoreError> Run(
        const std::vector<std::string>& args);

    std::filesystem::path dir_;
    std::shared_ptr<log::Logger> log_;
};

}  // namespace lucien::store

#endif  // LUCIEN_STORE_GIT_H