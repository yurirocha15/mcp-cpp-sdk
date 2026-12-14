#pragma once

#include "support/hang_guard.hpp"

#include "mcp/c/mcp.h"
#include "mcp/client/client.hpp"
#include "mcp/core/async.hpp"
#include "mcp/server/server.hpp"

#include <gtest/gtest.h>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

/// What the tests of the C interface (mcp/c/mcp.h) share.
namespace c_api_test {

/// A form with one required string.
inline constexpr const char* g_name_form =
    R"({"type":"object","properties":{"name":{"type":"string"}},"required":["name"]})";

/// Latin-1 text, which is not UTF-8.
inline constexpr const char* g_not_utf8 = "caf\xe9";

/// The deepest nesting of arrays and objects mcp.h allows in JSON text given to the SDK.
inline constexpr std::size_t g_max_json_depth = 64;

/// A JSON object that nests arrays so that it is @p depth levels deep, itself included.
inline std::string nested_json(std::size_t depth) {
    return R"({"deep":)" + std::string(depth - 1, '[') + std::string(depth - 1, ']') + "}";
}

/// A flag that one thread sets and others wait for.
class Signal {
   public:
    void set() {
        {
            const std::scoped_lock lock(mutex_);
            set_ = true;
        }
        changed_.notify_all();
    }

    /// Whether the flag was set within @p timeout.
    bool wait(std::chrono::milliseconds timeout = g_hang_guard) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, timeout, [this] { return set_; });
    }

    [[nodiscard]] bool is_set() {
        const std::scoped_lock lock(mutex_);
        return set_;
    }

   private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool set_ = false;
};

/// A value that a callback's thread writes and the test's thread reads.
template <typename T>
class Guarded {
   public:
    void set(T value) {
        const std::scoped_lock lock(mutex_);
        value_ = std::move(value);
    }

    [[nodiscard]] T get() const {
        const std::scoped_lock lock(mutex_);
        return value_;
    }

    /// Changes the value in place.
    void update(const std::function<void(T&)>& change) {
        const std::scoped_lock lock(mutex_);
        change(value_);
    }

   private:
    mutable std::mutex mutex_;
    T value_{};
};

inline std::string http_url(std::uint16_t port) {
    return "http://127.0.0.1:" + std::to_string(port) + "/mcp";
}

/// The text of @p text, which is freed; empty for NULL.
inline std::string take_text(char* text) {
    std::string copy = text != nullptr ? text : "";
    mcp_string_free(text);
    return copy;
}

/// Options of a C++ client that speaks 2026-07-28 when @p modern, and 2025-11-25 otherwise.
inline mcp::ClientOptions client_options(bool modern) {
    mcp::ClientOptions options;
    options.protocol =
        modern ? mcp::ClientProtocol::pinned("2026-07-28") : mcp::ClientProtocol::legacy();
    return options;
}

inline std::string era_name(const ::testing::TestParamInfo<bool>& info) {
    return info.param ? "Modern" : "Legacy";
}

/// A server callback of any kind, as a function that may capture.
using Body = std::function<void(mcp_ctx*, const std::string&)>;

/// The mcp_tool_fn, mcp_resource_fn or mcp_prompt_fn whose user_data is a Body.
inline void run_body(mcp_ctx* ctx, const char* input, void* user_data) {
    (*static_cast<const Body*>(user_data))(ctx, input);
}

/// What mcp_ctx_elicit_form() gave a callback.
struct Asked {
    mcp_status status = MCP_ERROR;
    mcp_elicit_action action = MCP_ELICIT_CANCEL;
    /// The content, or "(null)" when the call left it NULL.
    std::string content;
    /// The last error's message, for a status other than MCP_OK.
    std::string message;
};

inline Asked ask(mcp_ctx* ctx, const char* schema = g_name_form) {
    Asked asked;
    char* content = nullptr;
    asked.status = mcp_ctx_elicit_form(ctx, "Who are you?", schema, &asked.action, &content);
    asked.content = content != nullptr ? content : "(null)";
    mcp_string_free(content);
    if (asked.status != MCP_OK) {
        asked.message = mcp_last_error_message();
    }
    return asked;
}

/// A C server that serves HTTP on a port the system chose, on a thread of its own.
class CServer {
   public:
    CServer() { EXPECT_EQ(mcp_server_create("c-server", "1.0", &server_), MCP_OK); }
    ~CServer() { destroy(); }
    CServer(const CServer&) = delete;
    CServer& operator=(const CServer&) = delete;
    CServer(CServer&&) = delete;
    CServer& operator=(CServer&&) = delete;

    [[nodiscard]] mcp_server* get() const { return server_; }

    /// Registers a tool that takes any arguments. Call it before start().
    void add_tool(const char* name, Body body) {
        bodies_.push_back(std::move(body));
        EXPECT_EQ(mcp_server_add_tool(server_, name, nullptr, R"({"type":"object"})", run_body,
                                      &bodies_.back()),
                  MCP_OK)
            << mcp_last_error_message();
    }

    /// Starts the run and waits until it listens.
    void start() {
        run_ = std::thread([this] { run_status_ = mcp_server_run_http(server_, "127.0.0.1", 0); });
        ASSERT_TRUE(eventually([this] { return port() != 0; })) << "the server never listened";
    }

    [[nodiscard]] std::uint16_t port() const {
        std::uint16_t port = 0;
        EXPECT_EQ(mcp_server_bound_port(server_, &port), MCP_OK);
        return port;
    }

    [[nodiscard]] std::string url() const { return http_url(port()); }

    /// Waits for the run to return, and gives its status.
    mcp_status join() {
        if (run_.joinable()) {
            run_.join();
        }
        return run_status_;
    }

    /// Stops the run, waits for it to return, and gives its status.
    mcp_status stop() {
        EXPECT_EQ(mcp_server_stop(server_), MCP_OK);
        return join();
    }

    /// Destroys the server, which stops its run, and gives the status of mcp_server_destroy().
    mcp_status destroy() {
        const mcp_status status = mcp_server_destroy(server_);
        if (status == MCP_OK) {
            server_ = nullptr;
        }
        join();
        return status;
    }

   private:
    mcp_server* server_ = nullptr;
    std::deque<Body> bodies_;
    std::thread run_;
    mcp_status run_status_ = MCP_ERROR;
};

/// A C++ server that serves HTTP on a port the system chose, on a thread of its own.
class CppServer {
   public:
    /// @param modern Whether it serves 2026-07-28 requests, which a client that chooses for
    ///               itself then sends; otherwise only sessions that start with initialize.
    explicit CppServer(bool modern) : server_("cpp-server", "1.0") {
        if (!modern) {
            server_.set_protocol_policy({.serve_modern = false});
        }
    }
    ~CppServer() { stop(); }
    CppServer(const CppServer&) = delete;
    CppServer& operator=(const CppServer&) = delete;
    CppServer(CppServer&&) = delete;
    CppServer& operator=(CppServer&&) = delete;

    [[nodiscard]] mcp::Server& server() { return server_; }

    /// Starts the run and waits until it listens. @p configure is given to run_http().
    void start(std::function<void(mcp::StreamableHttpSessionManager&)> configure = {}) {
        run_ = std::thread([this, configure = std::move(configure)] {
            mcp::HttpRunOptions options;
            options.configure = configure;
            server_.run_http("127.0.0.1", 0, options);
        });
        ASSERT_TRUE(eventually([this] { return server_.bound_port() != 0; }))
            << "the server never listened";
    }

    [[nodiscard]] std::string url() const { return http_url(server_.bound_port()); }

    void stop() {
        if (run_.joinable()) {
            server_.stop();
            run_.join();
        }
    }

   private:
    mcp::Server server_;
    std::thread run_;
};

/// Completes with @p answer once @p release is set, without holding the event loop meanwhile.
inline mcp::Task<mcp::ElicitResult> answer_once(std::shared_ptr<std::atomic<bool>> release,
                                                std::shared_ptr<const mcp::ElicitResult> answer) {
    while (!release->load()) {
        boost::asio::steady_timer timer(co_await boost::asio::this_coro::executor,
                                        std::chrono::milliseconds(2));
        co_await timer.async_wait(boost::asio::use_awaitable);
    }
    co_return *answer;
}

/// An accepted form with @p content.
inline mcp::ElicitResult accepted(nlohmann::json content) {
    mcp::ElicitResult answer;
    answer.action = mcp::ElicitAction::eAccept;
    answer.content = std::move(content);
    return answer;
}

/**
 * @brief An elicitation handler of a C++ client that sets @p asked when the question arrives and
 *        answers @p answer once @p release is set.
 *
 * @details The client's event loop goes on while it waits, so the client can still cancel or close.
 */
inline mcp::Client::ElicitationHandler answer_when(Signal& asked,
                                                   std::shared_ptr<std::atomic<bool>> release,
                                                   mcp::ElicitResult answer) {
    auto shared_answer = std::make_shared<const mcp::ElicitResult>(std::move(answer));
    return [&asked, release = std::move(release),
            shared_answer](const mcp::ElicitRequestParams&) -> mcp::Task<mcp::ElicitResult> {
        asked.set();
        return answer_once(release, shared_answer);
    };
}

/// An elicitation handler of a C++ client that answers @p answer at once.
inline mcp::Client::ElicitationHandler answer_with(mcp::ElicitResult answer) {
    auto shared_answer = std::make_shared<const mcp::ElicitResult>(std::move(answer));
    auto release = std::make_shared<std::atomic<bool>>(true);
    return [release, shared_answer](const mcp::ElicitRequestParams&) -> mcp::Task<mcp::ElicitResult> {
        return answer_once(release, shared_answer);
    };
}

}  // namespace c_api_test
