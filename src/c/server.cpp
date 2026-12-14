// The functions of mcp/c/mcp.h for servers.
//
// Coroutines here follow docs/contributing.rst "Known Issues": no std::string in a coroutine
// frame, and nothing but named values in a co_await expression.

#include "mcp/detail/c/support.hpp"
#include "mcp/detail/constants.hpp"
#include "mcp/detail/server/run_control.hpp"

#include <mcp/c/mcp.h>
#include <mcp/core/async.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/detail/json_dump.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/http_session_manager.hpp>
#include <mcp/transport/transport.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mcp::detail::c_api {
namespace {

/// The type mcp_tool_fn, mcp_resource_fn and mcp_prompt_fn share.
using CallbackFunction = void (*)(mcp_ctx*, const char*, void*);

enum class CallbackKind : std::uint8_t {
    eTool,
    eResource,
    ePrompt,
};

/// What a callback set through its mcp_ctx.
struct CallbackOutput {
    std::vector<std::string> texts;
    std::optional<nlohmann::json> structured;
    std::optional<std::string> error;
};

/// One registered callback.
struct Registration {
    mcp_server* server;
    CallbackKind kind;
    CallbackFunction function;
    void* user_data;
    /// Makes the request's result of what the callback set, or throws the error that answers it.
    std::function<nlohmann::json(CallbackOutput&&)> result;
};

/// What the handler coroutine of one request and the callback thread that runs its function
/// share. The mutex guards every member.
struct Bridge {
    std::mutex mutex;
    /// Notified when call_done or abandoned becomes true.
    std::condition_variable changed;
    /// The Context call the function waits for, until the coroutine takes it.
    std::function<Task<void>(Context&)> pending;
    bool call_done = false;
    std::exception_ptr call_error;
    /// The call failed because the request is over: the transport to its client is closed, or
    /// Context::is_cancelled() held right after the failure.
    bool request_over = false;
    /// The function returned; output and threw are set.
    bool finished = false;
    CallbackOutput output;
    bool threw = false;
    /// The coroutine's frame is gone: it returned, threw or was destroyed.
    bool abandoned = false;
    /// The request's Context; null once abandoned.
    Context* context = nullptr;
    /// Resumes the coroutine; empty once abandoned.
    std::optional<LoopWake> wake;
};

}  // namespace
}  // namespace mcp::detail::c_api

struct mcp_server {
    mcp_server(std::string_view name, std::string_view version) : server(name, version) {}

    mcp::Server server;
    /// Guards the members below, down to waiting_limit.
    std::mutex mutex;
    /// Notified when running becomes false.
    std::condition_variable run_ended;
    bool running = false;
    /// A run has started, so what must be set before the first run is refused.
    bool has_run = false;
    unsigned callback_threads = mcp::detail::constants::c_api::g_DEFAULT_CALLBACK_THREADS;
    std::optional<unsigned> max_waiting;
    mcp_bearer_validator_fn bearer_validator = nullptr;
    void* bearer_user_data = nullptr;
    std::optional<std::vector<std::string>> allowed_origins;
    /// Made by the first run, and not changed until the server is destroyed.
    std::unique_ptr<mcp::detail::c_api::CallbackThreads> threads;
    /// The most callbacks that may wait for a client's answer at once; set by the first run.
    unsigned waiting_limit = 0;
    /// The callbacks that wait for a client's answer.
    std::atomic<unsigned> waiting{0};
};

struct mcp_ctx {
    mcp_server* server;
    std::shared_ptr<mcp::detail::c_api::Bridge> bridge;
    mcp::detail::c_api::CallbackKind kind;
    mcp::detail::c_api::CallbackOutput output;
};

namespace mcp::detail::c_api {
namespace {

mcp_server& checked(mcp_server* server) {
    require_argument(server != nullptr, "server");
    return *server;
}

mcp_ctx& checked(mcp_ctx* ctx) {
    require_argument(ctx != nullptr, "ctx");
    return *ctx;
}

StatusError abandoned() {
    return {MCP_ABANDONED,
            "The request is over: it was cancelled or expired, its client is gone or the server "
            "is stopping"};
}

/// Refuses, once a run has started, what must be set before the first one. Call with the server's
/// mutex held.
void require_no_run(const mcp_server& server) {
    if (server.has_run) {
        throw StatusError(MCP_WRONG_STATE, "This must be called before the server's first run");
    }
}

/// Tells the callback thread, when the handler coroutine's frame goes, that nothing makes its
/// Context calls any more.
class AbandonGuard {
   public:
    explicit AbandonGuard(std::shared_ptr<Bridge> bridge) : bridge_(std::move(bridge)) {}
    ~AbandonGuard() {
        const std::scoped_lock lock(bridge_->mutex);
        bridge_->abandoned = true;
        bridge_->context = nullptr;
        bridge_->wake.reset();
        bridge_->pending = nullptr;
        bridge_->changed.notify_all();
    }
    AbandonGuard(const AbandonGuard&) = delete;
    AbandonGuard& operator=(const AbandonGuard&) = delete;
    AbandonGuard(AbandonGuard&&) = delete;
    AbandonGuard& operator=(AbandonGuard&&) = delete;

   private:
    std::shared_ptr<Bridge> bridge_;
};

/// Runs the function of @p registration on the calling callback thread, unless its request is
/// over already, and tells the handler coroutine that it returned.
void run_function(const Registration& registration, const std::shared_ptr<Bridge>& bridge,
                  const std::string& input) {
    mcp_ctx ctx{
        .server = registration.server,
        .bridge = bridge,
        .kind = registration.kind,
        .output = {},
    };
    bool wanted = false;
    {
        const std::scoped_lock lock(bridge->mutex);
        wanted = !bridge->abandoned;
    }
    bool threw = false;
    if (wanted) {
        const CallbackScope scope(registration.server, false);
        try {
            registration.function(&ctx, input.c_str(), registration.user_data);
        } catch (...) {
            threw = true;
        }
    }
    const std::scoped_lock lock(bridge->mutex);
    bridge->output = std::move(ctx.output);
    bridge->threw = threw;
    bridge->finished = true;
    if (bridge->wake) {
        bridge->wake->notify();
    }
}

/**
 * @brief The handler of a registered callback.
 *
 * @details The function runs on a callback thread. This coroutine makes the Context calls the
 * function asks for, on the executor the SDK runs the handler on, until the function returns: a
 * question of a 2026-07-28 request reaches the client only while no code of the handler runs on
 * that executor, which a function that blocked there would prevent.
 *
 * @param input The text the function is given: a tool's or prompt's arguments, or a resource's
 *              URI.
 */
Task<nlohmann::json> serve(std::shared_ptr<const Registration> registration, Context& context,
                           std::shared_ptr<const std::string> input) {
    auto bridge = std::make_shared<Bridge>();
    const AbandonGuard guard(bridge);
    const boost::asio::any_io_executor executor = co_await boost::asio::this_coro::executor;
    const LoopWake wake(executor);
    {
        const std::scoped_lock lock(bridge->mutex);
        bridge->context = &context;
        bridge->wake = wake;
    }
    const bool queued = registration->server->threads->submit(
        [registration, bridge, input] { run_function(*registration, bridge, *input); });
    if (!queued) {
        throw std::runtime_error("The server is being destroyed");
    }
    for (;;) {
        std::function<Task<void>(Context&)> call;
        bool finished = false;
        {
            const std::scoped_lock lock(bridge->mutex);
            call = std::exchange(bridge->pending, nullptr);
            finished = bridge->finished;
        }
        if (call) {
            std::exception_ptr failure;
            bool client_gone = false;
            try {
                co_await call(context);
            } catch (const TransportError& error) {
                failure = std::current_exception();
                // The session marks its requests cancelled only once it has seen the transport end.
                client_gone = error.kind() == TransportError::Kind::eClosed;
            } catch (...) {
                failure = std::current_exception();
            }
            const std::scoped_lock lock(bridge->mutex);
            bridge->call_done = true;
            bridge->call_error = failure;
            bridge->request_over = client_gone || (failure != nullptr && context.is_cancelled());
            bridge->changed.notify_all();
            continue;
        }
        if (finished) {
            break;
        }
        co_await wake.wait();
    }
    if (bridge->threw) {
        throw callback_failure();
    }
    co_return registration->result(std::move(bridge->output));
}

/**
 * @brief Has the handler coroutine of @p ctx await @p call, and blocks until it has.
 *
 * @param call May refer to the caller's variables: the coroutine uses it only while this waits.
 * @throws StatusError With MCP_ABANDONED when the request is over, before or because of the call;
 *         otherwise what @p call throws.
 */
void call_on_handler(mcp_ctx& ctx, std::function<Task<void>(Context&)> call) {
    Bridge& bridge = *ctx.bridge;
    std::unique_lock lock(bridge.mutex);
    if (bridge.abandoned) {
        throw abandoned();
    }
    bridge.pending = std::move(call);
    bridge.call_done = false;
    bridge.call_error = nullptr;
    bridge.request_over = false;
    bridge.wake->notify();
    bridge.changed.wait(lock, [&bridge] { return bridge.call_done || bridge.abandoned; });
    if (!bridge.call_done || bridge.request_over) {
        throw abandoned();
    }
    if (bridge.call_error) {
        std::rethrow_exception(bridge.call_error);
    }
}

nlohmann::json tool_result(CallbackOutput&& output) {
    if (output.error) {
        return nlohmann::json(make_tool_error_result(std::move(*output.error)));
    }
    CallToolResult result;
    for (auto& text : output.texts) {
        result.content.emplace_back(TextContent{.text = std::move(text)});
    }
    if (output.structured) {
        if (result.content.empty()) {
            result.content.emplace_back(TextContent{.text = dump_json(*output.structured)});
        }
        result.structuredContent = std::move(*output.structured);
    }
    return nlohmann::json(std::move(result));
}

/// @throws RequestError The error that answers a resource or prompt request whose callback called
///         mcp_ctx_set_error().
void throw_if_failed(const CallbackOutput& output) {
    if (output.error) {
        throw RequestError(mcp::constants::jsonrpc::g_INTERNAL_ERROR, *output.error);
    }
}

/// Counts a callback that waits for a client's answer, and refuses one past the server's limit.
class WaitingSlot {
   public:
    explicit WaitingSlot(mcp_server& server) : server_(server) {
        if (server_.waiting.fetch_add(1) >= server_.waiting_limit) {
            server_.waiting.fetch_sub(1);
            throw StatusError(MCP_BUSY,
                              "As many callbacks as mcp_server_set_max_waiting() allows already "
                              "wait for a client");
        }
    }
    ~WaitingSlot() { server_.waiting.fetch_sub(1); }
    WaitingSlot(const WaitingSlot&) = delete;
    WaitingSlot& operator=(const WaitingSlot&) = delete;
    WaitingSlot(WaitingSlot&&) = delete;
    WaitingSlot& operator=(WaitingSlot&&) = delete;

   private:
    mcp_server& server_;
};

/// @throws StatusError With MCP_UNSUPPORTED when the client of @p ctx did not declare form
///         elicitation. A 2026-07-28 request asked all the same would end with an error.
void require_form_elicitation(mcp_ctx& ctx) {
    const std::scoped_lock lock(ctx.bridge->mutex);
    if (ctx.bridge->abandoned) {
        throw abandoned();
    }
    const ClientCapabilities* declared = ctx.bridge->context->client_capabilities();
    // An elicitation capability without modes declares form mode.
    const bool form =
        declared != nullptr && declared->elicitation.has_value() &&
        (declared->elicitation->form.has_value() || !declared->elicitation->url.has_value());
    if (!form) {
        throw StatusError(MCP_UNSUPPORTED, "The client did not declare form elicitation");
    }
}

Task<void> elicit_into(Context& context, const ElicitRequestParams& params, const InputOptions& options,
                       ElicitResult& answer) {
    answer = co_await context.elicit(params, options);
}

/// Asks the client of @p ctx the question @p question makes, and gives each failure its status.
void ask(mcp_ctx& ctx, std::function<Task<void>(Context&)> question) {
    const WaitingSlot slot(*ctx.server);
    try {
        call_on_handler(ctx, std::move(question));
    } catch (const StatusError&) {
        throw;
    } catch (const nlohmann::json::exception& error) {
        throw StatusError(MCP_INVALID_ANSWER,
                          std::string("The client's answer is malformed: ") + error.what());
    } catch (const std::invalid_argument& error) {
        throw StatusError(MCP_INVALID_ANSWER,
                          std::string("The client's answer is malformed: ") + error.what());
    } catch (const std::exception& error) {
        // The request goes on, so the client answered with an error or not in time.
        throw StatusError(MCP_NO_ANSWER, error.what());
    }
}

/// Counts a run of @p server, and makes its callback threads before the first one.
class RunScope {
   public:
    explicit RunScope(mcp_server& server) : server_(server) {
        const std::scoped_lock lock(server_.mutex);
        if (server_.running) {
            throw StatusError(MCP_WRONG_STATE, "Another run of this server is in progress");
        }
        if (!server_.threads) {
            server_.waiting_limit =
                server_.max_waiting.value_or(std::max(server_.callback_threads - 1, 1U));
            server_.threads = std::make_unique<CallbackThreads>(server_.callback_threads);
        }
        server_.has_run = true;
        server_.running = true;
    }
    ~RunScope() {
        // Notified with the mutex held: mcp_server_destroy() frees the server, and this condition
        // variable with it, once it sees no run and has the mutex.
        const std::scoped_lock lock(server_.mutex);
        server_.running = false;
        // A stop that came after the run had deregistered is not for the next run.
        ServerRunAccess::control(server_.server)->drop_pending_stop();
        server_.run_ended.notify_all();
    }
    RunScope(const RunScope&) = delete;
    RunScope& operator=(const RunScope&) = delete;
    RunScope(RunScope&&) = delete;
    RunScope& operator=(RunScope&&) = delete;

   private:
    mcp_server& server_;
};

/// Ends the run of @p server in progress, if any, also one that has not registered with the SDK
/// yet. Call with the server's mutex held.
void stop_run(const mcp_server& server) {
    if (server.running) {
        ServerRunAccess::control(server.server)->stop_all_or_next();
    }
}

void configure_http(mcp_server& server, StreamableHttpSessionManager& http) {
    if (server.allowed_origins) {
        http.set_allowed_origins(*server.allowed_origins);
    }
    if (server.bearer_validator != nullptr) {
        http.set_bearer_token_validator([&server](std::string_view token) -> TokenValidation {
            // The strings mcp.h gives a callback are UTF-8.
            if (!is_utf8(token)) {
                return false;
            }
            const std::string text(token);
            const CallbackScope scope(&server, true);
            return call_application(
                [&] { return server.bearer_validator(text.c_str(), server.bearer_user_data) != 0; });
        });
    }
}

}  // namespace
}  // namespace mcp::detail::c_api

namespace c_api = mcp::detail::c_api;

extern "C" {

mcp_status mcp_server_create(const char* name, const char* version, mcp_server** server) {
    return c_api::guard([&] {
        c_api::require_argument(server != nullptr, "server");
        *server = nullptr;
        const std::string_view server_name = c_api::text_argument(name, "name");
        const std::string_view server_version = c_api::text_argument(version, "version");
        auto created = std::make_unique<mcp_server>(server_name, server_version);
        // Declared so that the clients of sessions that have logging/setLevel may send it, which
        // sets the level mcp_ctx_log() filters by.
        created->server.capabilities().logging = nlohmann::json::object();
        *server = created.release();
    });
}

mcp_status mcp_server_destroy(mcp_server* server) {
    return c_api::guard([&] {
        if (server == nullptr) {
            return;
        }
        if (c_api::CallbackScope::active(server)) {
            throw c_api::StatusError(MCP_WRONG_THREAD,
                                     "A server cannot be destroyed from one of its own callbacks");
        }
        {
            std::unique_lock lock(server->mutex);
            c_api::stop_run(*server);
            server->run_ended.wait(lock, [&] { return !server->running; });
        }
        if (server->threads) {
            server->threads->close();
        }
        delete server;
    });
}

mcp_status mcp_server_set_callback_threads(mcp_server* server, unsigned threads) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        if (threads == 0) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "threads must be at least 1");
        }
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.callback_threads = threads;
    });
}

mcp_status mcp_server_set_max_waiting(mcp_server* server, unsigned callbacks) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        if (callbacks == 0) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "callbacks must be at least 1");
        }
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.max_waiting = callbacks;
    });
}

mcp_status mcp_server_set_question_timeout_ms(mcp_server* server, uint32_t timeout_ms) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        if (timeout_ms == 0) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "timeout_ms must be at least 1");
        }
        const std::chrono::milliseconds timeout(timeout_ms);
        mcp::MrtrOptions waiting;
        waiting.ttl = timeout;
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.server.set_reverse_request_timeout(timeout);
        state.server.set_mrtr_options(std::move(waiting));
    });
}

mcp_status mcp_server_on_deprecation(mcp_server* server, mcp_deprecation_fn fn, void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.server.on_deprecation(c_api::deprecation_handler(&state, fn, user_data));
    });
}

mcp_status mcp_server_add_tool(mcp_server* server, const char* name, const char* description,
                               const char* input_schema_json, mcp_tool_fn fn, void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        mcp::Tool tool;
        tool.name = c_api::text_argument(name, "name");
        c_api::require_argument(input_schema_json != nullptr, "input_schema_json");
        c_api::require_argument(fn != nullptr, "fn");
        tool.description = c_api::optional_text_argument(description, "description");
        tool.inputSchema = c_api::parse_argument(input_schema_json, "input_schema_json");
        const auto registration = std::make_shared<const c_api::Registration>(c_api::Registration{
            .server = &state,
            .kind = c_api::CallbackKind::eTool,
            .function = fn,
            .user_data = user_data,
            .result = c_api::tool_result,
        });
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.server.add_raw_tool(
            tool,
            [registration](mcp::Context& context,
                           const nlohmann::json& arguments) -> mcp::Task<nlohmann::json> {
                return c_api::serve(
                    registration, context,
                    std::make_shared<const std::string>(mcp::detail::dump_json(arguments)));
            });
    });
}

mcp_status mcp_server_add_text_resource(mcp_server* server, const char* uri, const char* name,
                                        const char* mime_type, mcp_resource_fn fn, void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        mcp::Resource resource;
        resource.uri = c_api::text_argument(uri, "uri");
        resource.name = c_api::text_argument(name, "name");
        c_api::require_argument(fn != nullptr, "fn");
        resource.mimeType =
            c_api::optional_text_argument(mime_type, "mime_type").value_or("text/plain");
        const auto registration = std::make_shared<const c_api::Registration>(c_api::Registration{
            .server = &state,
            .kind = c_api::CallbackKind::eResource,
            .function = fn,
            .user_data = user_data,
            .result =
                [uri = resource.uri, mime_type = resource.mimeType](c_api::CallbackOutput&& output) {
                    c_api::throw_if_failed(output);
                    mcp::ReadResourceResult result;
                    for (auto& text : output.texts) {
                        result.contents.emplace_back(mcp::TextResourceContents{
                            .uri = uri,
                            .text = std::move(text),
                            .mimeType = mime_type,
                            .meta = {},
                        });
                    }
                    return nlohmann::json(std::move(result));
                },
        });
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.server.add_resource<nlohmann::json, nlohmann::json>(
            resource,
            [registration](mcp::Context& context,
                           const nlohmann::json& params) -> mcp::Task<nlohmann::json> {
                return c_api::serve(
                    registration, context,
                    std::make_shared<const std::string>(params.at("uri").get<std::string>()));
            });
        // The SDK records resources/subscribe for mcp_server_notify_resource_updated().
        state.server.capabilities().resources->subscribe = true;
    });
}

mcp_status mcp_server_add_text_prompt(mcp_server* server, const char* name, const char* description,
                                      const char* arguments_json, mcp_prompt_fn fn, void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        mcp::Prompt prompt;
        prompt.name = c_api::text_argument(name, "name");
        c_api::require_argument(fn != nullptr, "fn");
        prompt.description = c_api::optional_text_argument(description, "description");
        std::vector<mcp::PromptArgument> declared;
        if (arguments_json != nullptr) {
            declared = c_api::argument_as<std::vector<mcp::PromptArgument>>(
                c_api::parse_argument(arguments_json, "arguments_json"), "arguments_json");
            prompt.arguments = declared;
        }
        const auto registration = std::make_shared<const c_api::Registration>(c_api::Registration{
            .server = &state,
            .kind = c_api::CallbackKind::ePrompt,
            .function = fn,
            .user_data = user_data,
            .result =
                [prompt_description = prompt.description](c_api::CallbackOutput&& output) {
                    c_api::throw_if_failed(output);
                    mcp::GetPromptResult result;
                    for (auto& text : output.texts) {
                        result.messages.push_back(mcp::PromptMessage{
                            .role = mcp::Role::eUser,
                            .content = mcp::TextContent{.text = std::move(text)},
                        });
                    }
                    result.description = prompt_description;
                    return nlohmann::json(std::move(result));
                },
        });
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.server.add_prompt<nlohmann::json, nlohmann::json>(
            prompt,
            [registration, declared](mcp::Context& context,
                                     const nlohmann::json& params) -> mcp::Task<nlohmann::json> {
                nlohmann::json arguments = nlohmann::json::object();
                if (const auto given = params.find("arguments");
                    given != params.end() && given->is_object()) {
                    arguments = *given;
                }
                for (const auto& argument : declared) {
                    if (argument.required.value_or(false) && !arguments.contains(argument.name)) {
                        throw mcp::RequestError(mcp::constants::jsonrpc::g_INVALID_PARAMS,
                                                "Missing required argument: " + argument.name);
                    }
                }
                return c_api::serve(
                    registration, context,
                    std::make_shared<const std::string>(mcp::detail::dump_json(arguments)));
            });
    });
}

mcp_status mcp_server_set_bearer_validator(mcp_server* server, mcp_bearer_validator_fn fn,
                                           void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.bearer_validator = fn;
        state.bearer_user_data = user_data;
    });
}

mcp_status mcp_server_set_allowed_origins(mcp_server* server, const char* const* origins,
                                          size_t count) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        c_api::require_argument(origins != nullptr || count == 0, "origins");
        std::vector<std::string> allowed;
        allowed.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            allowed.emplace_back(c_api::text_argument(origins[i], "Each origin"));
        }
        const std::scoped_lock lock(state.mutex);
        c_api::require_no_run(state);
        state.allowed_origins = std::move(allowed);
    });
}

mcp_status mcp_server_run_stdio(mcp_server* server) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        const c_api::RunScope run(state);
        state.server.run_stdio();
    });
}

mcp_status mcp_server_run_http(mcp_server* server, const char* host, uint16_t port) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        c_api::require_argument(host != nullptr, "host");
        boost::system::error_code not_an_address;
        static_cast<void>(boost::asio::ip::make_address(host, not_an_address));
        if (not_an_address) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "host must be an IP address");
        }
        const c_api::RunScope run(state);
        mcp::HttpRunOptions options;
        options.configure = [&state](mcp::StreamableHttpSessionManager& http) {
            c_api::configure_http(state, http);
        };
        state.server.run_http(host, port, options);
    });
}

mcp_status mcp_server_stop(mcp_server* server) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        const std::scoped_lock lock(state.mutex);
        c_api::stop_run(state);
    });
}

mcp_status mcp_server_bound_port(mcp_server* server, uint16_t* port) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        c_api::require_argument(port != nullptr, "port");
        *port = state.server.bound_port();
    });
}

mcp_status mcp_server_notify_resource_updated(mcp_server* server, const char* uri) {
    return c_api::guard([&] {
        auto& state = c_api::checked(server);
        const std::string resource(c_api::text_argument(uri, "uri"));
        if (c_api::CallbackScope::active_on_loop(&state)) {
            throw c_api::StatusError(MCP_WRONG_THREAD,
                                     "The server's event loop cannot wait for itself to send");
        }
        state.server.sync().notify_resource_updated(resource);
    });
}

mcp_status mcp_ctx_add_text(mcp_ctx* ctx, const char* text) {
    return c_api::guard([&] {
        auto& call = c_api::checked(ctx);
        call.output.texts.emplace_back(c_api::text_argument(text, "text"));
    });
}

mcp_status mcp_ctx_set_structured(mcp_ctx* ctx, const char* json) {
    return c_api::guard([&] {
        auto& call = c_api::checked(ctx);
        c_api::require_argument(json != nullptr, "json");
        if (call.kind != c_api::CallbackKind::eTool) {
            throw c_api::StatusError(MCP_WRONG_STATE, "Only a tool's result has structured content");
        }
        auto structured = c_api::parse_argument(json, "json");
        if (!structured.is_object()) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "json must be a JSON object");
        }
        call.output.structured = std::move(structured);
    });
}

mcp_status mcp_ctx_set_error(mcp_ctx* ctx, const char* message) {
    return c_api::guard([&] {
        auto& call = c_api::checked(ctx);
        call.output.error = c_api::text_argument(message, "message");
    });
}

int mcp_ctx_is_cancelled(const mcp_ctx* ctx) {
    if (ctx == nullptr) {
        return 1;
    }
    try {
        const std::scoped_lock lock(ctx->bridge->mutex);
        return ctx->bridge->abandoned || ctx->bridge->context->is_cancelled() ? 1 : 0;
    } catch (...) {
        return 1;
    }
}

mcp_status mcp_ctx_report_progress(mcp_ctx* ctx, double progress, double total, const char* message) {
    return c_api::guard([&] {
        auto& call = c_api::checked(ctx);
        if (!std::isfinite(progress) || !std::isfinite(total)) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "progress and total must be finite");
        }
        const std::optional<double> known_total =
            total > 0 ? std::optional<double>(total) : std::nullopt;
        const std::optional<std::string> text = c_api::optional_text_argument(message, "message");
        c_api::call_on_handler(call, [&](mcp::Context& context) {
            return context.report_progress(progress, known_total, text);
        });
    });
}

mcp_status mcp_ctx_log(mcp_ctx* ctx, mcp_log_level level, const char* logger, const char* message) {
    return c_api::guard([&] {
        auto& call = c_api::checked(ctx);
        const std::string_view text = c_api::text_argument(message, "message");
        const mcp::LoggingLevel log_level = c_api::logging_level(level);
        const std::optional<std::string> logger_name = c_api::optional_text_argument(logger, "logger");
        c_api::call_on_handler(
            call, [&](mcp::Context& context) { return context.log(log_level, text, logger_name); });
    });
}

mcp_status mcp_ctx_elicit_form(mcp_ctx* ctx, const char* message, const char* requested_schema_json,
                               mcp_elicit_action* action, char** content_json) {
    return c_api::guard([&] {
        c_api::require_argument(content_json != nullptr, "content_json");
        *content_json = nullptr;
        auto& call = c_api::checked(ctx);
        mcp::ElicitRequestFormParams form;
        form.message = c_api::text_argument(message, "message");
        c_api::require_argument(requested_schema_json != nullptr, "requested_schema_json");
        c_api::require_argument(action != nullptr, "action");
        form.requestedSchema = c_api::parse_argument(requested_schema_json, "requested_schema_json");
        // Both throw std::invalid_argument, before anything is sent: the first for a schema that
        // is not a flat object of the primitive fields a form has, the second for one the answer
        // could not be checked against.
        static_cast<void>(mcp::ElicitationSchema::from_json_schema(form.requestedSchema));
        const auto schema = mcp::CompiledSchema::compile(form.requestedSchema);
        const mcp::ElicitRequestParams params(std::move(form));
        c_api::require_form_elicitation(call);
        // The content is checked below, which gives a mismatch its own status.
        mcp::InputOptions options;
        options.validate_content = false;
        mcp::ElicitResult answer{};
        c_api::ask(call, [&](mcp::Context& context) {
            return c_api::elicit_into(context, params, options, answer);
        });
        if (answer.action != mcp::ElicitAction::eAccept) {
            *action =
                answer.action == mcp::ElicitAction::eDecline ? MCP_ELICIT_DECLINE : MCP_ELICIT_CANCEL;
            return;
        }
        const nlohmann::json content =
            answer.content ? std::move(*answer.content) : nlohmann::json::object();
        const auto checked_content = schema.validate(content);
        if (!checked_content.valid) {
            throw c_api::StatusError(MCP_INVALID_ANSWER,
                                     "The answer does not match the requested schema: " +
                                         mcp::describe_violations(checked_content));
        }
        *content_json = c_api::duplicate(mcp::detail::dump_json(content));
        *action = MCP_ELICIT_ACCEPT;
    });
}

}  // extern "C"
