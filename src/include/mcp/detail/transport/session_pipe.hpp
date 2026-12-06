#pragma once

#include <mcp/core/async.hpp>
#include <mcp/transport/transport.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mcp {
class Server;
}  // namespace mcp

namespace mcp::detail {

class PushedSession;

/// What a session of a StreamableHttpSessionManager or of the HTTP+SSE transport and its Server
/// exchange. The manager hands the server each client message as the JSON it parsed, posted to the
/// session's strand in the order given; each message the server writes goes straight to the
/// manager's router, in the order written. Neither direction runs a coroutine per message, and an
/// idle session waits in none.
class SessionPipe final : public ITransport, public std::enable_shared_from_this<SessionPipe> {
   public:
    /// Takes each message the server writes, with the id of the client request it was written as
    /// related to, as JSON text, or null.
    using Router = std::function<void(std::string message, const std::string* related_request)>;
    /// Called once, when either side closes the pipe.
    using CloseHandler = std::function<void()>;
    /// Awaited before each answer to a request and each message related to one goes to the router;
    /// it may hold the message back. The messages that belong to no request pass it by.
    using WriteGate = std::function<Task<void>()>;

    /// An empty @p gate holds nothing back. The server writes one message at a time, so a gate
    /// that waits keeps the later writes in order. Every message of the session is attributed to
    /// @p principal, which may be empty.
    SessionPipe(Router router, CloseHandler on_close, WriteGate gate = {}, std::string principal = {});
    ~SessionPipe() override;
    SessionPipe(const SessionPipe&) = delete;
    SessionPipe& operator=(const SessionPipe&) = delete;
    SessionPipe(SessionPipe&&) = delete;
    SessionPipe& operator=(SessionPipe&&) = delete;

    /// Starts the session of @p server, served on @p strand, which takes every message delivered
    /// from now on. Call once, before deliver() and before the pipe is shared with another thread;
    /// close() then ends the session and destroys the Server.
    /// @throws std::runtime_error When @p server already has a session.
    void serve(std::unique_ptr<Server> server, const boost::asio::any_io_executor& strand);

    /// Hands @p message to the server. Throws TransportError (eClosed) once the pipe is closed.
    void deliver(nlohmann::json message);

    /// Throws TransportError (eClosed): the server takes its messages from deliver().
    Task<std::string> read_message() override;
    Task<void> write_message(std::string_view message) override;
    Task<void> write_related_message(std::string_view message,
                                     std::string_view related_request) override;
    void close() override;

    /// True with a gate: a message of no request does not wait behind an answer the gate holds.
    [[nodiscard]] bool overlapping_writes() const noexcept override { return static_cast<bool>(gate_); }

    /// The raw `id` of the request @p message answers, or nothing when it is not a response.
    [[nodiscard]] static std::optional<std::string> answered_request(std::string_view message);

   private:
    Router router_;
    CloseHandler on_close_;
    WriteGate gate_;
    std::shared_ptr<const std::string> principal_;
    std::atomic<bool> closed_{false};
    std::unique_ptr<PushedSession> session_;
};

}  // namespace mcp::detail
