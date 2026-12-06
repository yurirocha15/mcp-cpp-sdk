#include "mcp/detail/transport/session_pipe.hpp"

#include <mcp/detail/json/jsonrpc_envelope.hpp>
#include <mcp/detail/json_dump.hpp>

#include "mcp/detail/server/pushed_session.hpp"

#include <utility>

namespace mcp::detail {

SessionPipe::SessionPipe(Router router, CloseHandler on_close, WriteGate gate, std::string principal)
    : router_(std::move(router)),
      on_close_(std::move(on_close)),
      gate_(std::move(gate)),
      principal_(principal.empty() ? nullptr
                                   : std::make_shared<const std::string>(std::move(principal))) {}

SessionPipe::~SessionPipe() = default;

void SessionPipe::serve(std::unique_ptr<Server> server, const boost::asio::any_io_executor& strand) {
    session_ = std::make_unique<PushedSession>(std::move(server), shared_from_this(), strand);
}

void SessionPipe::deliver(nlohmann::json message) {
    if (closed_.load(std::memory_order_acquire)) {
        throw TransportError(TransportError::Kind::eClosed, "transport closed");
    }
    session_->push(std::move(message), principal_);
}

Task<std::string> SessionPipe::read_message() {
    throw TransportError(TransportError::Kind::eClosed, "transport closed");
}

Task<void> SessionPipe::write_message(std::string_view message) {
    if (closed_.load(std::memory_order_acquire)) {
        throw TransportError(TransportError::Kind::eClosed, "transport closed");
    }
    // An answer keeps the gate; a message of no request does not wait for one that is behind.
    if (gate_ && answered_request(message)) {
        co_await gate_();
        if (closed_.load(std::memory_order_acquire)) {
            throw TransportError(TransportError::Kind::eClosed, "transport closed");
        }
    }
    router_(std::string(message), nullptr);
    co_return;
}

Task<void> SessionPipe::write_related_message(std::string_view message,
                                              std::string_view related_request) {
    if (closed_.load(std::memory_order_acquire)) {
        throw TransportError(TransportError::Kind::eClosed, "transport closed");
    }
    if (gate_) {
        co_await gate_();
        if (closed_.load(std::memory_order_acquire)) {
            throw TransportError(TransportError::Kind::eClosed, "transport closed");
        }
    }
    const std::string related(related_request);
    router_(std::string(message), &related);
    co_return;
}

std::optional<std::string> SessionPipe::answered_request(std::string_view message) {
    if (const auto envelope = scan_jsonrpc_envelope(message, EnvelopeScan::eOwnAnswer)) {
        if (envelope->id.empty() || !envelope->has_result_or_error) {
            return std::nullopt;
        }
        return std::string(envelope->id);
    }
    const auto parsed = nlohmann::json::parse(message, nullptr, false);
    if (!parsed.is_object() || !parsed.contains("id") ||
        !(parsed.contains("result") || parsed.contains("error"))) {
        return std::nullopt;
    }
    return mcp::detail::dump_json(parsed.at("id"));
}

void SessionPipe::close() {
    if (closed_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (on_close_) {
        on_close_();
    }
    if (session_) {
        session_->end();
    }
}

}  // namespace mcp::detail
