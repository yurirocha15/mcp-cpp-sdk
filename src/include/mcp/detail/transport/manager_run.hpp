#pragma once

namespace mcp {

class StreamableHttpSessionManager;

namespace detail {

/// Keeps Server::stop() from closing the manager, so that Server::run_http() drains it instead.
void leave_stop_to_run(StreamableHttpSessionManager& manager);

}  // namespace detail

}  // namespace mcp
