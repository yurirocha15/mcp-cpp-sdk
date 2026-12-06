#pragma once

#include <mcp/core/export.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/transport.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <nlohmann/json.hpp>

#include <memory>
#include <string>

namespace mcp::detail {

/// A session of a Server whose transport hands it each client message, in place of a read loop
/// that waits for the next one, so that an idle session holds no coroutine.
class MCP_API PushedSession {
   public:
    /// Starts a session of @p server on @p transport, served on @p strand.
    /// @throws std::runtime_error When @p server already has a session.
    PushedSession(std::unique_ptr<Server> server, std::shared_ptr<ITransport> transport,
                  const boost::asio::any_io_executor& strand);

    /// Hands the Server @p message from @p principal, which may be null. May be called from any
    /// thread, also while end() runs. The messages are taken in the order given; one that reaches
    /// the session after its end began is dropped.
    void push(nlohmann::json message, std::shared_ptr<const std::string> principal) const;

    /// Ends the session as the end of its transport does, and hands the Server to that end, which
    /// destroys it. Call once.
    void end();

   private:
    std::unique_ptr<Server> server_;
    // Weak, as the session owns its transport, which owns this.
    std::weak_ptr<Server::Impl> impl_;
    std::weak_ptr<Server::Session> session_;
};

}  // namespace mcp::detail
