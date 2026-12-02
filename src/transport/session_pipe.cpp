#include "mcp/detail/transport/session_pipe.hpp"

#include <mcp/detail/json/jsonrpc_envelope.hpp>
#include <mcp/detail/json_dump.hpp>

#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <chrono>
#include <utility>

namespace mcp::detail {

SessionPipe::SessionPipe(const boost::asio::any_io_executor& strand, Router router,
                         CloseHandler on_close, WriteGate gate, std::string principal)
    : strand_(strand),
      signal_(strand),
      router_(std::move(router)),
      on_close_(std::move(on_close)),
      gate_(std::move(gate)),
      principal_(principal.empty() ? nullptr
                                   : std::make_shared<const std::string>(std::move(principal))) {}

void SessionPipe::deliver(nlohmann::json message) {
    std::scoped_lock lock(mutex_);
    if (closed_.load(std::memory_order_acquire)) {
        throw TransportError(TransportError::Kind::eClosed, "transport closed");
    }
    incoming_.push_back(std::move(message));
    wake_reader();
}

void SessionPipe::wake_reader() {
    if (!reader_waiting_) {
        return;
    }
    reader_waiting_ = false;
    // The timer belongs to the strand the read loop waits on.
    boost::asio::post(strand_, [self = shared_from_this()] { self->signal_.cancel(); });
}

Task<std::optional<nlohmann::json>> SessionPipe::next_message() {
    for (;;) {
        {
            std::scoped_lock lock(mutex_);
            if (!incoming_.empty()) {
                std::optional<nlohmann::json> message(std::move(incoming_.front()));
                incoming_.pop_front();
                co_return message;
            }
            if (closed_.load(std::memory_order_acquire)) {
                co_return std::nullopt;
            }
            reader_waiting_ = true;
            signal_.expires_at(std::chrono::steady_clock::time_point::max());
        }
        // A wake is posted to this strand, so it runs once this wait has started.
        boost::system::error_code ignored;
        co_await signal_.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
}

Task<std::string> SessionPipe::read_message() {
    auto message = co_await next_message();
    if (!message) {
        throw TransportError(TransportError::Kind::eClosed, "transport closed");
    }
    co_return mcp::detail::dump_json(*message);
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
    {
        std::scoped_lock lock(mutex_);
        wake_reader();
    }
    if (on_close_) {
        on_close_();
    }
}

}  // namespace mcp::detail
