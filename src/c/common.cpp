#include "mcp/detail/c/support.hpp"
#include "mcp/detail/constants.hpp"
#include "mcp/detail/json/peer_json.hpp"
#include "mcp/detail/text/unicode.hpp"

#include <mcp/c/mcp.h>
#include <mcp/client/error.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/detail/json_dump.hpp>
#include <mcp/transport/transport.hpp>

#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <optional>
#include <system_error>
#include <type_traits>

#ifndef MCP_C_API_VERSION
#error "CMakeLists.txt defines MCP_C_API_VERSION, the SDK's version, for this file"
#endif

namespace mcp::detail::c_api {

namespace {

struct LastError {
    std::string message;
    std::optional<std::string> data;
    std::int32_t code = 0;
};

thread_local LastError g_last_error;

/// The innermost CallbackScope of the calling thread.
thread_local const CallbackScope* g_callback_scope = nullptr;

/// @p text with '?' for each byte that is not part of well-formed UTF-8. An exception's message
/// may quote the input it refused.
std::string well_formed_utf8(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t index = 0; index < text.size();) {
        const std::size_t length = unicode::decode_utf8(text, index).length;
        if (length == 0) {
            result += '?';
            ++index;
        } else {
            result.append(text.substr(index, length));
            index += length;
        }
    }
    return result;
}

mcp_status fail(mcp_status status, const char* message, std::int32_t code = 0,
                std::optional<std::string> data = std::nullopt) {
    g_last_error.message = well_formed_utf8(message);
    g_last_error.code = code;
    g_last_error.data = std::move(data);
    return status;
}

mcp_status fail(mcp_status status, const McpError& error) {
    std::optional<std::string> data;
    if (error.data()) {
        data = dump_json(*error.data());
    }
    return fail(status, error.what(), error.code(), std::move(data));
}

Task<void> wait_for_cancel(std::shared_ptr<boost::asio::steady_timer> timer) {
    boost::system::error_code ignored;
    co_await timer->async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
}

}  // namespace

mcp_status record_current_exception() noexcept {
    try {
        try {
            throw;
        } catch (const StatusError& error) {
            return fail(error.status(), error.what());
        } catch (const PeerError& error) {
            return fail(MCP_REQUEST_ERROR, error);
        } catch (const McpError& error) {
            // The SDK's own code for a connection that failed or closed.
            const bool closed = error.code() == mcp::constants::jsonrpc::g_CONNECTION_CLOSED;
            return fail(closed ? MCP_TRANSPORT_ERROR : MCP_REQUEST_ERROR, error);
        } catch (const std::invalid_argument& error) {
            return fail(MCP_INVALID_ARGUMENT, error.what());
        } catch (const std::logic_error& error) {
            return fail(MCP_WRONG_STATE, error.what());
        } catch (const TransportError& error) {
            // A listener or a server process that could not be set up is the system's refusal.
            const bool refused = error.kind() == TransportError::Kind::eConnect;
            return fail(refused ? MCP_SYSTEM_ERROR : MCP_TRANSPORT_ERROR, error.what());
        } catch (const std::system_error& error) {
            return fail(MCP_SYSTEM_ERROR, error.what());
        } catch (const boost::system::system_error& error) {
            return fail(MCP_SYSTEM_ERROR, error.what());
        } catch (const std::bad_alloc& error) {
            return fail(MCP_OUT_OF_MEMORY, error.what());
        } catch (const std::exception& error) {
            return fail(MCP_ERROR, error.what());
        } catch (...) {
            return fail(MCP_ERROR, "an exception that is not a std::exception");
        }
    } catch (...) {
        // No memory for the message.
        g_last_error.message.clear();
        g_last_error.data.reset();
        g_last_error.code = 0;
        return MCP_OUT_OF_MEMORY;
    }
}

void require_argument(bool given, std::string_view name) {
    if (!given) {
        throw StatusError(MCP_INVALID_ARGUMENT, std::string(name) + " must not be NULL");
    }
}

char* duplicate(std::string_view text) {
    auto* copy = static_cast<char*>(std::malloc(text.size() + 1));
    if (copy == nullptr) {
        throw std::bad_alloc();
    }
    std::memcpy(copy, text.data(), text.size());
    copy[text.size()] = '\0';
    return copy;
}

bool is_utf8(std::string_view text) {
    for (std::size_t index = 0; index < text.size();) {
        const std::size_t length = unicode::decode_utf8(text, index).length;
        if (length == 0) {
            return false;
        }
        index += length;
    }
    return true;
}

std::string_view text_argument(const char* text, std::string_view name) {
    require_argument(text != nullptr, name);
    const std::string_view view(text);
    if (!is_utf8(view)) {
        throw StatusError(MCP_INVALID_ARGUMENT, std::string(name) + " is not valid UTF-8");
    }
    return view;
}

std::optional<std::string> optional_text_argument(const char* text, std::string_view name) {
    if (text == nullptr) {
        return std::nullopt;
    }
    return std::string(text_argument(text, name));
}

nlohmann::json parse_argument(const char* text, std::string_view name) {
    const std::string_view document(text);
    if (exceeds_json_depth(document, mcp::detail::constants::c_api::g_MAX_JSON_DEPTH)) {
        throw StatusError(MCP_INVALID_ARGUMENT,
                          std::string(name) + " nests arrays and objects deeper than " +
                              std::to_string(mcp::detail::constants::c_api::g_MAX_JSON_DEPTH) +
                              " levels");
    }
    try {
        return nlohmann::json::parse(document.begin(), document.end());
    } catch (const nlohmann::json::exception& error) {
        throw StatusError(MCP_INVALID_ARGUMENT, std::string(name) + " is not JSON: " + error.what());
    }
}

LoggingLevel logging_level(const mcp_log_level& level) {
    static_assert(static_cast<int>(LoggingLevel::eEmergency) == MCP_LOG_EMERGENCY &&
                      static_cast<int>(LoggingLevel::eDebug) == MCP_LOG_DEBUG,
                  "mcp_log_level has the values of LoggingLevel");
    std::underlying_type_t<mcp_log_level> raw{};
    std::memcpy(&raw, &level, sizeof raw);
    const auto value = static_cast<std::int64_t>(raw);
    if (value < MCP_LOG_EMERGENCY || value > MCP_LOG_DEBUG) {
        throw StatusError(MCP_INVALID_ARGUMENT, "level is not a value of mcp_log_level");
    }
    return static_cast<LoggingLevel>(value);
}

std::runtime_error callback_failure() {
    return std::runtime_error("A callback of the application threw an exception");
}

CallbackScope::CallbackScope(const void* owner, bool on_loop) noexcept
    : owner_(owner), on_loop_(on_loop), outer_(g_callback_scope) {
    g_callback_scope = this;
}

CallbackScope::~CallbackScope() { g_callback_scope = outer_; }

bool CallbackScope::active(const void* owner) noexcept {
    for (const auto* scope = g_callback_scope; scope != nullptr; scope = scope->outer_) {
        if (scope->owner_ == owner) {
            return true;
        }
    }
    return false;
}

bool CallbackScope::active_on_loop(const void* owner) noexcept {
    for (const auto* scope = g_callback_scope; scope != nullptr; scope = scope->outer_) {
        if (scope->owner_ == owner && scope->on_loop_) {
            return true;
        }
    }
    return false;
}

CallbackThreads::CallbackThreads(std::size_t count) {
    threads_.reserve(count);
    try {
        for (std::size_t i = 0; i < count; ++i) {
            threads_.emplace_back([this] { run(); });
        }
    } catch (...) {
        close();
        throw;
    }
}

CallbackThreads::~CallbackThreads() { close(); }

bool CallbackThreads::submit(std::function<void()> call) {
    {
        const std::scoped_lock lock(mutex_);
        if (closed_) {
            return false;
        }
        queue_.push_back(std::move(call));
    }
    ready_.notify_one();
    return true;
}

void CallbackThreads::close() {
    {
        const std::scoped_lock lock(mutex_);
        closed_ = true;
    }
    ready_.notify_all();
    for (auto& thread : threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
}

void CallbackThreads::run() {
    for (;;) {
        std::function<void()> call;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return closed_ || !queue_.empty(); });
            if (queue_.empty()) {
                return;
            }
            call = std::move(queue_.front());
            queue_.pop_front();
        }
        call();
    }
}

LoopWake::LoopWake(boost::asio::any_io_executor executor)
    : executor_(std::move(executor)),
      timer_(std::make_shared<boost::asio::steady_timer>(
          executor_, std::chrono::steady_clock::time_point::max())) {}

void LoopWake::notify() const {
    boost::asio::post(executor_, [timer = timer_] { timer->cancel(); });
}

Task<void> LoopWake::wait() const { return wait_for_cancel(timer_); }

DeprecationHandler deprecation_handler(const void* owner, mcp_deprecation_fn callback,
                                       void* user_data) {
    if (callback == nullptr) {
        return [](const DeprecationNotice&) {};
    }
    return [owner, callback, user_data](const DeprecationNotice& notice) {
        const std::string name(notice.name);
        const std::string proposal(notice.proposal);
        const std::string migration(notice.migration);
        const CallbackScope scope(owner, true);
        call_application(
            [&] { callback(name.c_str(), proposal.c_str(), migration.c_str(), user_data); });
    };
}

}  // namespace mcp::detail::c_api

extern "C" {

const char* mcp_version() { return MCP_C_API_VERSION; }

const char* mcp_last_error_message() { return mcp::detail::c_api::g_last_error.message.c_str(); }

int32_t mcp_last_error_code() { return mcp::detail::c_api::g_last_error.code; }

const char* mcp_last_error_data() {
    const auto& data = mcp::detail::c_api::g_last_error.data;
    return data ? data->c_str() : nullptr;
}

void mcp_string_free(char* text) { std::free(text); }

}  // extern "C"
