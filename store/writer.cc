#include "writer.h"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <system_error>

#include "ulid/ulid.h"

namespace lucien::store {
namespace {

// Flattened IO error text: the errno reason only (writer.h discloses the
// divergence from Go's *fs.PathError shape).
StoreError IoError(int err_no) {
    return StoreError{StoreErrorKind::Io,
                      std::generic_category().message(err_no)};
}

StoreError IoError(const std::error_code& ec) {
    return StoreError{StoreErrorKind::Io, ec.message()};
}

// Unbiased rejection sampler over ulid::RandomSource: bytes >= 248 are
// redrawn (248 == 62 * 4), so each of the 62 characters is equiprobable.
class AlnumDrawer {
   public:
    explicit AlnumDrawer(ulid::EntropySource& source) : source_(source) {}

    char Next() {
        for (;;) {
            if (pos_ == buf_.size())
                Refill();
            const unsigned char b = buf_[pos_++];
            if (b < 248)
                return kChars[b % 62];
        }
    }

   private:
    void Refill() {
        source_.Fill(buf_);
        pos_ = 0;
    }

    static constexpr char kChars[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    ulid::EntropySource& source_;
    std::array<unsigned char, 10> buf_{};
    std::size_t pos_ = buf_.size();  // forces a refill on first use
};

// Best-effort temp cleanup, mirroring Go's defer-stat-remove: on any
// failure before the rename the temp file goes away; after a successful
// rename the guard is disarmed (the temp no longer exists).
struct TmpGuard {
    std::filesystem::path path;
    bool armed = false;
    TmpGuard() = default;
    ~TmpGuard() {
        if (armed && !path.empty()) {
            ::unlink(path.c_str());
        }
    }
    TmpGuard(const TmpGuard&)            = delete;
    TmpGuard& operator=(const TmpGuard&) = delete;
};

}  // namespace

std::expected<void, StoreError> WriteAtomic(const std::filesystem::path& path,
                                            std::span<const std::byte> data) {
    namespace fs       = std::filesystem;
    const fs::path dir = path.parent_path();

    // Temp file in the destination directory: ".tmp-" prefix, O_CREAT |
    // O_EXCL | O_WRONLY at 0600, retried on EEXIST like os.CreateTemp.
    ulid::RandomSource rng;  // thread-safe: Fill draws a thread_local device
    AlnumDrawer drawer(rng);
    TmpGuard guard;
    int fd = -1;
    for (int attempt = 0; attempt < 32 && fd < 0; ++attempt) {
        std::string suffix;
        suffix.reserve(12);
        for (int i = 0; i < 12; ++i)
            suffix += drawer.Next();
        const fs::path candidate = dir / (".tmp-" + suffix);
        fd = ::open(candidate.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                    0600);
        if (fd >= 0) {
            guard.path  = candidate;
            guard.armed = true;
        } else if (errno != EEXIST) {
            return std::unexpected(IoError(errno));
        }
    }
    if (fd < 0) {
        return std::unexpected(IoError(errno));  // suffix exhaustion
    }

    // Write-all loop (partial writes are legal on POSIX).
    std::size_t written = 0;
    while (written < data.size()) {
        const auto n =
            ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            const int err = errno;
            ::close(fd);
            fd = -1;
            return std::unexpected(IoError(err));
        }
        written += static_cast<std::size_t>(n);
    }

    if (::fsync(fd) != 0) {
        const int err = errno;
        ::close(fd);
        fd = -1;
        return std::unexpected(IoError(err));
    }
    // Go checks the close error too (store.go:715); mirror it.
    if (::close(fd) != 0) {
        const int err = errno;
        fd            = -1;
        return std::unexpected(IoError(err));
    }
    fd = -1;

    // Notes are private: explicit 0600 regardless of the O_CREAT mode and
    // any umask (store.go:718).
    std::error_code ec;
    fs::permissions(guard.path, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace, ec);
    if (ec) {
        return std::unexpected(IoError(ec));
    }

    fs::rename(guard.path, path, ec);
    if (ec) {
        return std::unexpected(IoError(ec));
    }
    guard.armed = false;  // the rename consumed the temp

    // Best-effort directory fsync: durability of the rename itself. All
    // errors swallowed, exactly like store.go:724-727.
    const int dir_fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (dir_fd >= 0) {
        ::fsync(dir_fd);
        ::close(dir_fd);
    }
    return {};
}

}  // namespace lucien::store
