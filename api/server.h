// The HTTP layer (DESIGN.md 5), counterpart of internal/api/server.go.
// Routing, bearer auth, the JSON envelope and the access log; the
// handlers themselves land slice by slice (4.2-4.5). Per-request state
// lives behind Store and Index; the Server bundles only the
// dependencies the handlers need (server.go:33-53).
//
// httplib is vendored bare (third_party/httplib, see its PROVENANCE.md
// for the sourcing ruling) and stays hidden behind the pimpl so
// consumers never compile the 24k-line header. The log lines carry the
// true socket peer (httplib fills req.remote_addr/remote_port from
// getpeername; X-Forwarded-For is honored only for trusted proxies,
// which the port never configures). Auth rides httplib's pre-request
// seam, the library's documented authentication point: it runs after
// the route matches and before the body is read, so a rejected request
// never buffers a body, and the bounce emits its access line from the
// same seam, keeping one line per request. Disclosed corners: httplib
// dispatches HEAD through the GET handler table with the body
// suppressed, so HEAD /v1/health answers 200 where Go's method-scoped
// health pattern sends HEAD into the authenticated subtree; methods
// without a handler table answer a bare 400 without an access line
// (builtin TRACE, CONNECT, PRI fall through routing; genuinely unknown
// methods die at parse); request targets over 8192 bytes answer a bare
// 414, the library's URI cap; an authenticated body over the library's
// 100 MB payload cap answers a bare 413 without envelope or access
// line (slice 4.3 reconciles per-route limits); httplib performs no
// path normalization, so
// dot-segment and double-slash targets route literally where Go's mux
// 301-redirects the cleaned path; and Go's mux 301-redirects "/v1" to
// "/v1/" where the port answers the JSON 404.

#ifndef LUCIEN_API_SERVER_H
#define LUCIEN_API_SERVER_H

#include <memory>
#include <string>

#include "config/config.h"
#include "index/index.h"
#include "log/log.h"
#include "store/store.h"

namespace httplib {
class Server;
}  // namespace httplib

namespace lucien::api {

// Server bundles the dependencies the handlers need and builds the
// router (server.go:33-53).
class Server {
   public:
    // logger nullptr -> log::Default() (server.go:43-45's nil ->
    // slog.Default()).
    Server(store::Store& s, index::Index& idx, const config::Config& cfg,
           std::shared_ptr<log::Logger> logger = nullptr);
    ~Server();

    Server(const Server&)            = delete;
    Server& operator=(const Server&) = delete;

    // Builds the httplib server with the route table, the auth gate
    // and the access log wired (server.go:57-87). The caller binds and
    // serves (slice 4.6 owns the listener contract); tests bind an
    // ephemeral loopback port via bind_to_any_port + listen_after_bind.
    // The returned server must not outlive this Server.
    std::unique_ptr<httplib::Server> BuildRouter() const;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lucien::api

#endif  // LUCIEN_API_SERVER_H
