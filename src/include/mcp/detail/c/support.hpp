#pragma once

/**
 * @file support.hpp
 * @brief What the sources of the C interface (mcp/c/mcp.h) share. Private to the library.
 */

#include <mcp/c/mcp.h>
#include <mcp/client/error.hpp>
#include <mcp/core/async.hpp>
#include <mcp/core/deprecation.hpp>
#include <mcp/protocol/notification.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/steady_timer.hpp>

#include <nlohmann/json.hpp>

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mcp::detail::c_api {

/// A failure whose status is decided where it is thrown.
class StatusError : public std::runtime_error {
   public:
    StatusError(mcp_status status, const std::string& message)
        : std::runtime_error(message), status_(status) {}

    [[nodiscard]] mcp_status status() const noexcept { return status_; }

   private:
    mcp_status status_;
};

/// The JSON-RPC error a peer answered a request with: MCP_REQUEST_ERROR whatever its code, also
/// mcp::constants::jsonrpc::g_CONNECTION_CLOSED, which otherwise says that the connection ended.
class PeerError : public McpError {
   public:
    explicit PeerError(const McpError& error) : McpError(error.error()) {}
};

/// Makes the exception being handled the calling thread's last error and returns its status.
mcp_status record_current_exception() noexcept;

/// Runs @p body, the whole of a function of the interface, and returns MCP_OK or the status of
/// what it threw.
template <typename Body>
mcp_status guard(Body&& body) noexcept {
    try {
        std::forward<Body>(body)();
        return MCP_OK;
    } catch (...) {
        return record_current_exception();
    }
}

/// @throws StatusError With MCP_INVALID_ARGUMENT when @p given is false, naming the argument
///         @p name.
void require_argument(bool given, std::string_view name);

/// A copy of @p text for the application, which frees it with mcp_string_free().
char* duplicate(std::string_view text);

/// Whether @p text is well-formed UTF-8.
bool is_utf8(std::string_view text);

/// @p text, the string argument @p name of the application.
/// @throws StatusError With MCP_INVALID_ARGUMENT when @p text is null or not well-formed UTF-8.
std::string_view text_argument(const char* text, std::string_view name);

/// As text_argument(), for an argument that may be null, which gives no value.
std::optional<std::string> optional_text_argument(const char* text, std::string_view name);

/// The JSON value of @p text, the argument @p name of the application.
/// @throws StatusError With MCP_INVALID_ARGUMENT when @p text is not JSON, or nests deeper than
///         mcp::detail::constants::c_api::g_MAX_JSON_DEPTH.
nlohmann::json parse_argument(const char* text, std::string_view name);

/// @p value, parsed from the argument @p name of the application, as a T.
/// @throws StatusError With MCP_INVALID_ARGUMENT when @p value is not of the shape of a T.
template <typename T>
T argument_as(const nlohmann::json& value, std::string_view name) {
    try {
        return value.get<T>();
    } catch (const nlohmann::json::exception& error) {
        throw StatusError(MCP_INVALID_ARGUMENT,
                          std::string(name) + " is not of the required shape: " + error.what());
    }
}

/// @p level, an argument of the application, read as its integer: a C caller may pass any int, and
/// in C++ loading one that is no enumerator as an mcp_log_level is undefined behaviour.
/// @throws StatusError With MCP_INVALID_ARGUMENT when @p level is not one of the enumerators.
LoggingLevel logging_level(const mcp_log_level& level);

/// What a function of the application leaves as when it throws, which the header forbids.
std::runtime_error callback_failure();

/// Calls @p callback, a call of a function of the application, on a thread of the SDK. An
/// exception leaves as callback_failure(), which the SDK handles as a handler's.
template <typename Callback>
decltype(auto) call_application(Callback&& callback) {
    try {
        return std::forward<Callback>(callback)();
    } catch (...) {
        throw callback_failure();
    }
}

/**
 * @brief Marks the calling thread as running a callback of a server or client until destroyed.
 *
 * @details Destroying the object from such a thread would wait for the thread itself, and so would
 * a blocking call from its event loop; the functions that would refuse with MCP_WRONG_THREAD.
 */
class CallbackScope {
   public:
    /// @param owner   The state of the server or client the callback belongs to.
    /// @param on_loop Whether the thread is the object's event loop.
    CallbackScope(const void* owner, bool on_loop) noexcept;
    ~CallbackScope();
    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;
    CallbackScope(CallbackScope&&) = delete;
    CallbackScope& operator=(CallbackScope&&) = delete;

    /// Whether the calling thread runs a callback of @p owner.
    [[nodiscard]] static bool active(const void* owner) noexcept;
    /// Whether the calling thread runs a callback of @p owner on its event loop.
    [[nodiscard]] static bool active_on_loop(const void* owner) noexcept;

   private:
    const void* owner_;
    bool on_loop_;
    const CallbackScope* outer_;
};

/// The threads that run the callbacks of a server or client, in the order the calls are queued.
class CallbackThreads {
   public:
    explicit CallbackThreads(std::size_t count);
    ~CallbackThreads();
    CallbackThreads(const CallbackThreads&) = delete;
    CallbackThreads& operator=(const CallbackThreads&) = delete;
    CallbackThreads(CallbackThreads&&) = delete;
    CallbackThreads& operator=(CallbackThreads&&) = delete;

    /// Queues @p call. Returns false, queueing nothing, once close() was called.
    bool submit(std::function<void()> call);

    /// Takes no more calls, runs the queued ones and joins the threads.
    void close();

   private:
    void run();

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::function<void()>> queue_;
    bool closed_ = false;
    std::vector<std::thread> threads_;
};

/**
 * @brief Lets a thread resume a coroutine that waits for it.
 *
 * @details notify() posts to the coroutine's executor, a strand, so it runs once the coroutine has
 * suspended: a coroutine that looks at what the thread left for it and then awaits wait() misses
 * no notification.
 */
class LoopWake {
   public:
    /// @param executor The executor of the coroutine that waits.
    explicit LoopWake(boost::asio::any_io_executor executor);

    /// Ends the wait in progress. From any thread, while the coroutine's frame exists: the
    /// executor's context does then.
    void notify() const;

    /// Completes at the next notify().
    [[nodiscard]] Task<void> wait() const;

   private:
    boost::asio::any_io_executor executor_;
    std::shared_ptr<boost::asio::steady_timer> timer_;
};

/// The handler that gives the deprecation notices of @p owner to @p callback, or drops them when
/// @p callback is null.
DeprecationHandler deprecation_handler(const void* owner, mcp_deprecation_fn callback, void* user_data);

}  // namespace mcp::detail::c_api
