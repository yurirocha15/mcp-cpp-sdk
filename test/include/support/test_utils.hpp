#pragma once

#include "mcp/client/client.hpp"
#include "mcp/core/async.hpp"
#include "mcp/server/server.hpp"

#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <mcp/core/constants.hpp>
#include <memory>
#include <queue>
#include <string>
#include <string_view>
#include <vector>

/// Options for a client that speaks only the protocol revisions that start with initialize, for
/// tests that script such a peer or use what only those revisions have (ping, shutdown, roots in
/// initialize), whatever the default protocol is.
inline mcp::ClientOptions legacy_client_options() {
    mcp::ClientOptions options;
    options.protocol = mcp::ClientProtocol::legacy();
    return options;
}

// Mock ITransport that queues scripted messages and captures outgoing writes. Suspends on a
// strand-wrapped timer when the incoming queue is empty; wakes on enqueue_message() or close().
class ScriptedTransport final : public mcp::ITransport {
   public:
    explicit ScriptedTransport(const boost::asio::any_io_executor& executor)
        : strand_(boost::asio::make_strand(executor)), timer_(strand_) {
        timer_.expires_at(std::chrono::steady_clock::time_point::max());
    }

    mcp::Task<std::string> read_message() override {
        for (;;) {
            if (closed_) {
                throw std::runtime_error("transport closed");
            }
            if (!incoming_.empty()) {
                auto msg = std::move(incoming_.front());
                incoming_.pop();
                co_return msg;
            }
            timer_.expires_at(std::chrono::steady_clock::time_point::max());
            try {
                co_await timer_.async_wait(boost::asio::use_awaitable);
            } catch (const boost::system::system_error& err) {
                if (err.code() != boost::asio::error::operation_aborted) {
                    throw;
                }
            }
        }
    }

    mcp::Task<mcp::IncomingMessage> read_incoming() override {
        auto message = co_await read_message();
        co_return mcp::IncomingMessage{.message = std::move(message), .principal = principal_};
    }

    /// The principal every message read afterwards is tagged with.
    void set_principal(std::string principal) { principal_ = std::move(principal); }

    mcp::Task<void> write_message(std::string_view message) override {
        // Copied first: the caller's view need not outlive a held write.
        std::string text(message);
        co_await boost::asio::post(strand_, boost::asio::use_awaitable);
        while (hold_writes_.load() && !closed_) {
            boost::asio::steady_timer pause(strand_, std::chrono::milliseconds(1));
            co_await pause.async_wait(boost::asio::use_awaitable);
        }
        written_.push_back(std::move(text));
        if (on_write_) {
            on_write_(written_.back());
        }
    }

    void close() override {
        closed_ = true;
        timer_.cancel();
    }

    void enqueue_message(std::string msg) {
        boost::asio::post(strand_, [this, m = std::move(msg)]() mutable {
            incoming_.push(std::move(m));
            timer_.cancel();
        });
    }

    void set_on_write(std::function<void(std::string_view)> callback) {
        on_write_ = std::move(callback);
    }

    /// While set, writes wait, as they do for a peer that stopped reading.
    void hold_writes(bool hold) { hold_writes_.store(hold); }

    /// Messages enqueued and not yet read. For a single-threaded io_context.
    [[nodiscard]] std::size_t unread() const { return incoming_.size(); }

    [[nodiscard]] const std::vector<std::string>& written() const { return written_; }
    [[nodiscard]] bool is_closed() const { return closed_; }
    [[nodiscard]] const boost::asio::strand<boost::asio::any_io_executor>& strand() const {
        return strand_;
    }

   private:
    boost::asio::strand<boost::asio::any_io_executor> strand_;
    boost::asio::steady_timer timer_;
    std::queue<std::string> incoming_;
    std::string principal_;
    std::vector<std::string> written_;
    std::function<void(std::string_view)> on_write_;
    bool closed_ = false;
    std::atomic<bool> hold_writes_{false};
};

/// An initialize request whose client declares @p capabilities.
inline nlohmann::json make_initialize_request(std::string_view id,
                                              nlohmann::json capabilities = nlohmann::json::object()) {
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"method", "initialize"},
        {"params",
         {{"protocolVersion", std::string(mcp::constants::protocol::g_LATEST_LEGACY_PROTOCOL_VERSION)},
          {"clientInfo", {{"name", "test-client"}, {"version", "0.1"}}},
          {"capabilities", std::move(capabilities)}}}};
}

/// The per-request `_meta` fields a 2026-07-28 request carries.
inline nlohmann::json make_modern_meta(std::string_view protocol_version = "2026-07-28") {
    return {{"io.modelcontextprotocol/protocolVersion", protocol_version},
            {"io.modelcontextprotocol/clientCapabilities", nlohmann::json::object()},
            {"io.modelcontextprotocol/clientInfo", {{"name", "test-client"}, {"version", "0.1"}}}};
}

/// A 2026-07-28 request: @p params with the per-request `_meta` fields added.
inline nlohmann::json make_modern_request(const nlohmann::json& id, std::string_view method,
                                          nlohmann::json params = nlohmann::json::object()) {
    params["_meta"] = make_modern_meta();
    return {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}};
}

/// A server/discover request, which carries the per-request `_meta` fields it requires.
inline nlohmann::json make_discover_request(const nlohmann::json& id) {
    return make_modern_request(id, "server/discover");
}

inline nlohmann::json make_shutdown_request(std::string_view id) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"method", "shutdown"}};
}

inline nlohmann::json make_initialized_notification() {
    return {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}};
}

inline nlohmann::json make_tool_call_request(std::string_view id, const std::string& tool_name,
                                             nlohmann::json arguments = nlohmann::json::object()) {
    return {{"jsonrpc", "2.0"},
            {"id", id},
            {"method", "tools/call"},
            {"params", {{"name", tool_name}, {"arguments", std::move(arguments)}}}};
}

inline nlohmann::json make_result_response(std::string_view id, nlohmann::json result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

inline nlohmann::json make_error_response(std::string_view id, int code, std::string_view message) {
    return {
        {"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", std::string(message)}}}};
}
