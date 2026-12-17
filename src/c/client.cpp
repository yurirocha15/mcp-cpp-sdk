// The functions of mcp/c/mcp.h for clients.
//
// Coroutines here follow docs/contributing.rst "Known Issues": no std::string in a coroutine
// frame, and nothing but named values in a co_await expression.

#include "mcp/detail/c/support.hpp"
#include "mcp/detail/net/application_headers.hpp"
#include "mcp/detail/net/http_connect.hpp"

#include <mcp/c/mcp.h>
#include <mcp/client/client.hpp>
#include <mcp/client/client_options.hpp>
#include <mcp/client/client_protocol.hpp>
#include <mcp/client/endpoint.hpp>
#include <mcp/client/error.hpp>
#include <mcp/client/request_options.hpp>
#include <mcp/client/sync_client.hpp>
#include <mcp/core/async.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/detail/json_dump.hpp>
#include <mcp/protocol/protocol.hpp>
#include <mcp/protocol/schema.hpp>
#include <mcp/transport/http_client.hpp>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/this_coro.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

struct mcp_client {
    mcp_client(mcp::Endpoint where, bool over_http) : endpoint(std::move(where)), http(over_http) {}

    mcp::Endpoint endpoint;
    /// Whether the endpoint is an HTTP one. Its transport reports a response stream that failed
    /// as a JSON-RPC error with mcp::constants::jsonrpc::g_CONNECTION_CLOSED, which nothing tells
    /// apart from an error of that code the server sent.
    bool http;
    /// Guards the members below, down to log_level.
    std::mutex mutex;
    std::optional<std::chrono::milliseconds> request_timeout;
    mcp::ClientProtocol protocol;
    /// Empty leaves the SDK's default, which writes the notices to standard error.
    mcp::DeprecationHandler on_deprecation;
    std::map<std::string, mcp::Client::NotificationHandler> notification_handlers;
    mcp_elicitation_fn elicitation = nullptr;
    void* elicitation_user_data = nullptr;
    /// A call of mcp_client_connect() is in progress.
    bool connecting = false;
    /// Made by mcp_client_connect(). A connect that fails frees it; once connected it is not
    /// changed until the client is destroyed.
    std::unique_ptr<mcp::Client> client;
    bool connected = false;
    /// Whether the session is of protocol revision 2026-07-28 or later; set once connected.
    bool modern = false;
    std::optional<mcp::LoggingLevel> log_level;
    /// Runs the elicitation callback, one request at a time. Made by mcp_client_connect() when
    /// there is such a callback, and changed only once the mcp::Client it serves is gone.
    std::unique_ptr<mcp::detail::c_api::CallbackThreads> elicitation_thread;
    /// mcp_client_close() or mcp_client_destroy() was called.
    std::atomic<bool> closed{false};
};

struct mcp_tool_result {
    bool is_error = false;
    std::vector<std::string> texts;
    std::optional<std::string> structured;
    std::string json;
};

struct mcp_elicitation {
    const nlohmann::json& requested_schema;
    std::optional<mcp::ElicitResult> answer;
};

namespace mcp::detail::c_api {
namespace {

mcp_client& checked(mcp_client* client) {
    require_argument(client != nullptr, "client");
    return *client;
}

/// Refuses, while mcp_client_connect() runs and once it succeeded, what must be set before it.
/// Call with the client's mutex held.
void require_not_connected(const mcp_client& client) {
    if (client.connecting || client.connected) {
        throw StatusError(MCP_WRONG_STATE, "This must be called before mcp_client_connect()");
    }
}

/// The connected client of a handle and the options of a request it makes now.
struct Session {
    Client& client;
    RequestOptions options;
    /// Whether the session is of protocol revision 2026-07-28 or later.
    bool modern;
    /// mcp_client::http of the handle.
    bool http;
};

/// @throws StatusError With MCP_WRONG_THREAD on the client's event loop, which a blocking call
///         would wait for, and with MCP_WRONG_STATE before the client is connected.
Session session(mcp_client* handle) {
    auto& state = checked(handle);
    if (CallbackScope::active_on_loop(&state)) {
        throw StatusError(MCP_WRONG_THREAD,
                          "A callback on the client's event loop cannot wait for that client");
    }
    const std::scoped_lock lock(state.mutex);
    if (!state.connected) {
        throw StatusError(MCP_WRONG_STATE, "The client is not connected");
    }
    RequestOptions options;
    // A 2026-07-28 request names the level of the log messages it wants.
    if (state.modern) {
        options.log_level = state.log_level;
    }
    return {
        .client = *state.client,
        .options = std::move(options),
        .modern = state.modern,
        .http = state.http,
    };
}

/// The failure of a call on a client that mcp_client_close() or mcp_client_destroy() closed.
McpError client_closed() {
    return McpError(mcp::constants::jsonrpc::g_CONNECTION_CLOSED, "The client is closed");
}

/// The failure of a request whose answer the SDK refused with @p error.
StatusError unusable_answer(const std::exception& error) {
    return {MCP_INVALID_ANSWER,
            std::string("The client cannot use the server's answer: ") + error.what()};
}

/**
 * @brief Runs @p request, a blocking request of @p session, and tells the peer's error apart
 *        from the SDK's.
 *
 * @details A peer may answer with mcp::constants::jsonrpc::g_CONNECTION_CLOSED, the code of the
 * SDK's own errors for a connection that ended. Such an McpError of a client that does not talk
 * HTTP is the peer's when the client is still open and no transport failure is nested in it, as
 * throw_transport_failure() nests one, and leaves as PeerError.
 *
 * The application's arguments are checked before the request, so an nlohmann::json::exception or
 * std::invalid_argument is about the server's answers, such as a result the SDK's decoders refuse
 * or a tool's output schema from tools/list that it cannot compile, and leaves as
 * unusable_answer().
 */
template <typename Request>
decltype(auto) sent(const Session& session, Request&& request) {
    try {
        return std::forward<Request>(request)();
    } catch (const McpError& error) {
        if (error.code() == mcp::constants::jsonrpc::g_CONNECTION_CLOSED && !session.http &&
            !session.client.is_closed() &&
            dynamic_cast<const std::nested_exception*>(&error) == nullptr) {
            throw PeerError(error);
        }
        throw;
    } catch (const nlohmann::json::exception& error) {
        throw unusable_answer(error);
    } catch (const std::invalid_argument& error) {
        throw unusable_answer(error);
    }
}

/// @p message of the SDK, with the names of C++ settings replaced by those of this interface.
std::string in_terms_of_this_interface(std::string message) {
    using Name = std::pair<std::string_view, std::string_view>;
    static constexpr std::array<Name, 3> s_names{
        Name{"ClientProtocol::legacy()", "mcp_client_set_protocol() with \"legacy\""},
        Name{"ClientProtocol::automatic()", "mcp_client_set_protocol() with NULL"},
        Name{"set_bearer_token_provider()", "the bearer_token argument"},
    };
    for (const auto& [theirs, ours] : s_names) {
        for (auto at = message.find(theirs); at != std::string::npos;
             at = message.find(theirs, at + ours.size())) {
            message.replace(at, theirs.size(), ours);
        }
    }
    return message;
}

/// The result @p result of a request as the text the application frees.
template <typename Result>
char* result_text(const Result& result) {
    return duplicate(dump_json(nlohmann::json(result)));
}

/// What the handler coroutine of one elicitation and the callback thread that asks the
/// application share. The mutex guards every member.
struct Question {
    std::mutex mutex;
    /// The callback returned, or was not called; answer is set if it answered.
    bool finished = false;
    std::optional<ElicitResult> answer;
    /// The coroutine's frame is gone.
    bool abandoned = false;
    /// Resumes the coroutine; empty once abandoned.
    std::optional<LoopWake> wake;
};

/// Tells the callback thread, when the handler coroutine's frame goes, that nothing waits for
/// the answer any more.
class QuestionGuard {
   public:
    explicit QuestionGuard(std::shared_ptr<Question> question) : question_(std::move(question)) {}
    ~QuestionGuard() {
        const std::scoped_lock lock(question_->mutex);
        question_->abandoned = true;
        question_->wake.reset();
    }
    QuestionGuard(const QuestionGuard&) = delete;
    QuestionGuard& operator=(const QuestionGuard&) = delete;
    QuestionGuard(QuestionGuard&&) = delete;
    QuestionGuard& operator=(QuestionGuard&&) = delete;

   private:
    std::shared_ptr<Question> question_;
};

struct ElicitationCallback {
    mcp_elicitation_fn function;
    void* user_data;
};

/// Calls @p callback with @p form on the calling callback thread, unless nothing waits for the
/// answer or the client is closed, and tells the handler coroutine what it answered.
void ask_application(mcp_client& client, ElicitationCallback callback,
                     const std::shared_ptr<Question>& question, const ElicitRequestFormParams& form) {
    mcp_elicitation request{.requested_schema = form.requestedSchema, .answer = std::nullopt};
    bool wanted = false;
    {
        const std::scoped_lock lock(question->mutex);
        wanted = !question->abandoned;
    }
    if (wanted && !client.closed.load()) {
        const std::string schema = dump_json(form.requestedSchema);
        const CallbackScope scope(&client, false);
        try {
            callback.function(&request, form.message.c_str(), schema.c_str(), callback.user_data);
        } catch (...) {
            request.answer.reset();
        }
    }
    const std::scoped_lock lock(question->mutex);
    question->answer = std::move(request.answer);
    question->finished = true;
    if (question->wake) {
        question->wake->notify();
    }
}

/// The handler of a form elicitation: has the client's callback thread ask the application, and
/// waits for it without holding up the client's event loop.
Task<ElicitResult> answer_form(mcp_client& client, ElicitationCallback callback,
                               std::shared_ptr<const ElicitRequestFormParams> form) {
    auto question = std::make_shared<Question>();
    const QuestionGuard guard(question);
    const boost::asio::any_io_executor executor = co_await boost::asio::this_coro::executor;
    const LoopWake wake(executor);
    {
        const std::scoped_lock lock(question->mutex);
        question->wake = wake;
    }
    const bool queued = client.elicitation_thread->submit(
        [&client, callback, question, form] { ask_application(client, callback, question, *form); });
    if (!queued) {
        throw std::runtime_error("The client is being destroyed");
    }
    for (;;) {
        bool finished = false;
        {
            const std::scoped_lock lock(question->mutex);
            finished = question->finished;
        }
        if (finished) {
            break;
        }
        co_await wake.wait();
    }
    if (!question->answer) {
        throw std::runtime_error("The client's elicitation callback did not answer");
    }
    co_return std::move(*question->answer);
}

/// Frees the mcp::Client of a connect that failed, in the order of mcp_client_destroy(), so that
/// the next mcp_client_connect() makes a new one.
void discard_failed_connection(mcp_client& client) {
    std::unique_ptr<Client> failed;
    {
        const std::scoped_lock lock(client.mutex);
        failed = std::move(client.client);
    }
    failed->close();
    if (client.elicitation_thread) {
        client.elicitation_thread->close();
    }
    failed.reset();
    const std::scoped_lock lock(client.mutex);
    client.elicitation_thread.reset();
    client.connecting = false;
}

mcp_elicitation& unanswered(mcp_elicitation* request) {
    require_argument(request != nullptr, "request");
    if (request->answer) {
        throw StatusError(MCP_WRONG_STATE, "The elicitation is already answered");
    }
    return *request;
}

}  // namespace
}  // namespace mcp::detail::c_api

namespace c_api = mcp::detail::c_api;

extern "C" {

mcp_status mcp_client_create_stdio(const char* const* argv, mcp_client** client) {
    return c_api::guard([&] {
        c_api::require_argument(client != nullptr, "client");
        *client = nullptr;
        c_api::require_argument(argv != nullptr, "argv");
        std::vector<std::string> command;
        for (std::size_t i = 0; argv[i] != nullptr; ++i) {
            command.emplace_back(argv[i]);
        }
        if (command.empty()) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "argv must name a program");
        }
        *client =
            std::make_unique<mcp_client>(mcp::Endpoint::stdio(std::move(command)), false).release();
    });
}

mcp_status mcp_client_create_http(const char* url, const char* bearer_token, mcp_client** client) {
    return c_api::guard([&] {
        c_api::require_argument(client != nullptr, "client");
        *client = nullptr;
        std::string address(c_api::text_argument(url, "url"));
        // Refuses now a URL that the transport would refuse when the client connects.
        try {
            static_cast<void>(mcp::detail::parse_http_url(address, "mcp_client_create_http()"));
        } catch (const std::invalid_argument& error) {
            throw std::invalid_argument(c_api::in_terms_of_this_interface(error.what()));
        }
        mcp::HttpEndpointOptions options;
        if (auto token = c_api::optional_text_argument(bearer_token, "bearer_token")) {
            if (!mcp::detail::is_field_value(*token)) {
                throw c_api::StatusError(MCP_INVALID_ARGUMENT,
                                         "bearer_token holds a control character");
            }
            options.configure = [token = std::move(*token)](mcp::HttpClientTransport& http) {
                http.set_bearer_token_provider([token] { return token; });
            };
        }
        *client = std::make_unique<mcp_client>(
                      mcp::Endpoint::http(std::move(address), std::move(options)), true)
                      .release();
    });
}

mcp_status mcp_client_destroy(mcp_client* client) {
    return c_api::guard([&] {
        if (client == nullptr) {
            return;
        }
        if (c_api::CallbackScope::active(client)) {
            throw c_api::StatusError(MCP_WRONG_THREAD,
                                     "A client cannot be destroyed from one of its own callbacks");
        }
        client->closed.store(true);
        if (client->client) {
            client->client->close();
        }
        // Before the mcp::Client goes: the callback thread wakes a coroutine of its event loop.
        if (client->elicitation_thread) {
            client->elicitation_thread->close();
        }
        // A callback still running on the event loop may call mcp_client_close(), which reads the
        // client under the mutex; ~Client waits for that callback, so it runs outside the mutex.
        decltype(client->client) owned;
        {
            const std::scoped_lock lock(client->mutex);
            owned = std::move(client->client);
        }
        owned.reset();
        delete client;
    });
}

mcp_status mcp_client_set_request_timeout_ms(mcp_client* client, uint32_t timeout_ms) {
    return c_api::guard([&] {
        auto& state = c_api::checked(client);
        if (timeout_ms == 0) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "timeout_ms must be at least 1");
        }
        const std::scoped_lock lock(state.mutex);
        c_api::require_not_connected(state);
        state.request_timeout = std::chrono::milliseconds(timeout_ms);
    });
}

mcp_status mcp_client_on_deprecation(mcp_client* client, mcp_deprecation_fn fn, void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(client);
        const std::scoped_lock lock(state.mutex);
        c_api::require_not_connected(state);
        state.on_deprecation = c_api::deprecation_handler(&state, fn, user_data);
    });
}

mcp_status mcp_client_on_notification(mcp_client* client, const char* method, mcp_notification_fn fn,
                                      void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(client);
        std::string name(c_api::text_argument(method, "method"));
        c_api::require_argument(fn != nullptr, "fn");
        if (name == mcp::constants::methods::g_NOTIFICATIONS_MESSAGE) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT,
                                     "mcp_client_on_log() receives notifications/message");
        }
        if (name == mcp::constants::methods::g_NOTIFICATIONS_CANCELLED) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT,
                                     "The client handles notifications/cancelled itself");
        }
        const std::scoped_lock lock(state.mutex);
        c_api::require_not_connected(state);
        state.notification_handlers[name] = [handle = &state, name, fn,
                                             user_data](const nlohmann::json& params) {
            const std::string text = mcp::detail::dump_json(params);
            const c_api::CallbackScope scope(handle, true);
            c_api::call_application([&] { fn(name.c_str(), text.c_str(), user_data); });
        };
    });
}

mcp_status mcp_client_on_log(mcp_client* client, mcp_log_fn fn, void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(client);
        c_api::require_argument(fn != nullptr, "fn");
        const std::scoped_lock lock(state.mutex);
        c_api::require_not_connected(state);
        state.notification_handlers[std::string(mcp::constants::methods::g_NOTIFICATIONS_MESSAGE)] =
            [handle = &state, fn, user_data](const nlohmann::json& params) {
                const auto message = params.get<mcp::LoggingMessageNotificationParams>();
                // A level that is none of LoggingLevel's reads as its first enumerator.
                if (nlohmann::json(message.level) != params.at("level")) {
                    return;
                }
                const std::string data = mcp::detail::dump_json(message.data);
                const char* logger = message.logger ? message.logger->c_str() : nullptr;
                const c_api::CallbackScope scope(handle, true);
                c_api::call_application([&] {
                    fn(static_cast<mcp_log_level>(message.level), logger, data.c_str(), user_data);
                });
            };
    });
}

mcp_status mcp_client_on_elicitation(mcp_client* client, mcp_elicitation_fn fn, void* user_data) {
    return c_api::guard([&] {
        auto& state = c_api::checked(client);
        c_api::require_argument(fn != nullptr, "fn");
        const std::scoped_lock lock(state.mutex);
        c_api::require_not_connected(state);
        state.elicitation = fn;
        state.elicitation_user_data = user_data;
    });
}

mcp_status mcp_client_set_protocol(mcp_client* client, const char* protocol) {
    return c_api::guard([&] {
        auto& state = c_api::checked(client);
        mcp::ClientProtocol chosen;
        if (protocol != nullptr) {
            const std::string_view name(protocol);
            // pinned() throws std::invalid_argument for a revision the SDK does not speak.
            chosen = name == "legacy" ? mcp::ClientProtocol::legacy()
                                      : mcp::ClientProtocol::pinned(std::string(name));
        }
        const std::scoped_lock lock(state.mutex);
        c_api::require_not_connected(state);
        state.protocol = std::move(chosen);
    });
}

mcp_status mcp_client_connect(mcp_client* client, const char* name, const char* version) {
    return c_api::guard([&] {
        auto& state = c_api::checked(client);
        const std::string_view client_name = c_api::text_argument(name, "name");
        const std::string_view client_version = c_api::text_argument(version, "version");
        mcp::Client* connecting = nullptr;
        {
            const std::scoped_lock lock(state.mutex);
            if (state.connecting || state.connected) {
                throw c_api::StatusError(
                    MCP_WRONG_STATE, "mcp_client_connect() is in progress or connected this client");
            }
            if (state.closed.load()) {
                throw c_api::client_closed();
            }
            mcp::ClientOptions options;
            if (state.request_timeout) {
                options.request_timeout = *state.request_timeout;
            }
            options.protocol = state.protocol;
            options.on_deprecation = state.on_deprecation;
            // mcp_elicitation_accept() checks the content, so that the callback can ask again.
            options.validate_elicitation_content = false;
            auto made = std::make_unique<mcp::Client>(state.endpoint, std::move(options));
            for (const auto& [method, handler] : state.notification_handlers) {
                made->on_notification(method, handler);
            }
            if (state.elicitation != nullptr) {
                state.elicitation_thread = std::make_unique<c_api::CallbackThreads>(1);
                const c_api::ElicitationCallback callback{
                    .function = state.elicitation,
                    .user_data = state.elicitation_user_data,
                };
                made->on_elicitation([handle = &state, callback](const mcp::ElicitRequestParams& params)
                                         -> mcp::Task<mcp::ElicitResult> {
                    const auto* form = std::get_if<mcp::ElicitRequestFormParams>(&params);
                    if (form == nullptr) {
                        throw std::runtime_error("This client answers form elicitations only");
                    }
                    return c_api::answer_form(
                        *handle, callback, std::make_shared<const mcp::ElicitRequestFormParams>(*form));
                });
            }
            state.client = std::move(made);
            state.connecting = true;
            connecting = state.client.get();
        }
        std::exception_ptr failure;
        try {
            const mcp::ConnectResult result = connecting->sync().connect(client_name, client_version);
            const std::scoped_lock lock(state.mutex);
            state.modern = result.era == mcp::ProtocolEra::eModern;
            state.connected = true;
            state.connecting = false;
            return;
        } catch (const mcp::McpError& error) {
            failure = std::make_exception_ptr(mcp::McpError(
                error.code(), c_api::in_terms_of_this_interface(error.message()), error.data()));
        } catch (const nlohmann::json::exception& error) {
            failure = std::make_exception_ptr(c_api::unusable_answer(error));
        } catch (const std::invalid_argument& error) {
            failure = std::make_exception_ptr(c_api::unusable_answer(error));
        } catch (...) {
            failure = std::current_exception();
        }
        // mcp::Client may blame the server for a close that the program made during the connect.
        if (state.closed.load()) {
            failure = std::make_exception_ptr(c_api::client_closed());
        }
        c_api::discard_failed_connection(state);
        std::rethrow_exception(failure);
    });
}

mcp_status mcp_client_set_log_level(mcp_client* client, mcp_log_level level) {
    return c_api::guard([&] {
        const mcp::LoggingLevel wanted = c_api::logging_level(level);
        const c_api::Session connected = c_api::session(client);
        // A 2026-07-28 session has no logging/setLevel: session() gives each request the level.
        if (!connected.modern) {
            c_api::sent(connected,
                        [&] { connected.client.sync().set_log_level(wanted, connected.options); });
        }
        const std::scoped_lock lock(client->mutex);
        client->log_level = wanted;
    });
}

mcp_status mcp_client_ping(mcp_client* client) {
    return c_api::guard([&] {
        const c_api::Session connected = c_api::session(client);
        c_api::sent(connected, [&] { connected.client.sync().ping(); });
    });
}

mcp_status mcp_client_call_tool(mcp_client* client, const char* name, const char* arguments_json,
                                mcp_tool_result** result) {
    return c_api::guard([&] {
        c_api::require_argument(result != nullptr, "result");
        *result = nullptr;
        const c_api::Session connected = c_api::session(client);
        const std::string tool(c_api::text_argument(name, "name"));
        const nlohmann::json arguments = arguments_json != nullptr
                                             ? c_api::parse_argument(arguments_json, "arguments_json")
                                             : nlohmann::json::object();
        if (!arguments.is_object()) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "arguments_json must be a JSON object");
        }
        const mcp::CallToolResult called = c_api::sent(connected, [&] {
            return connected.client.sync().call_tool(tool, arguments, connected.options);
        });
        auto made = std::make_unique<mcp_tool_result>();
        made->is_error = called.isError.value_or(false);
        for (const auto& block : called.content) {
            if (const auto* text = std::get_if<mcp::TextContent>(&block)) {
                made->texts.push_back(text->text);
            }
        }
        if (called.structuredContent) {
            made->structured = mcp::detail::dump_json(*called.structuredContent);
        }
        made->json = mcp::detail::dump_json(nlohmann::json(called));
        *result = made.release();
    });
}

int mcp_tool_result_is_error(const mcp_tool_result* result) {
    return result != nullptr && result->is_error ? 1 : 0;
}

size_t mcp_tool_result_text_count(const mcp_tool_result* result) {
    return result != nullptr ? result->texts.size() : 0;
}

const char* mcp_tool_result_text(const mcp_tool_result* result, size_t index) {
    return result != nullptr && index < result->texts.size() ? result->texts[index].c_str() : nullptr;
}

const char* mcp_tool_result_structured(const mcp_tool_result* result) {
    return result != nullptr && result->structured ? result->structured->c_str() : nullptr;
}

const char* mcp_tool_result_json(const mcp_tool_result* result) {
    return result != nullptr ? result->json.c_str() : nullptr;
}

void mcp_tool_result_free(mcp_tool_result* result) { delete result; }

mcp_status mcp_client_list_tools(mcp_client* client, const char* cursor, char** result_json) {
    return c_api::guard([&] {
        c_api::require_argument(result_json != nullptr, "result_json");
        *result_json = nullptr;
        const c_api::Session connected = c_api::session(client);
        const auto page = c_api::optional_text_argument(cursor, "cursor");
        *result_json = c_api::result_text(c_api::sent(
            connected, [&] { return connected.client.sync().list_tools(page, connected.options); }));
    });
}

mcp_status mcp_client_list_resources(mcp_client* client, const char* cursor, char** result_json) {
    return c_api::guard([&] {
        c_api::require_argument(result_json != nullptr, "result_json");
        *result_json = nullptr;
        const c_api::Session connected = c_api::session(client);
        const auto page = c_api::optional_text_argument(cursor, "cursor");
        *result_json = c_api::result_text(c_api::sent(connected, [&] {
            return connected.client.sync().list_resources(page, connected.options);
        }));
    });
}

mcp_status mcp_client_list_prompts(mcp_client* client, const char* cursor, char** result_json) {
    return c_api::guard([&] {
        c_api::require_argument(result_json != nullptr, "result_json");
        *result_json = nullptr;
        const c_api::Session connected = c_api::session(client);
        const auto page = c_api::optional_text_argument(cursor, "cursor");
        *result_json = c_api::result_text(c_api::sent(
            connected, [&] { return connected.client.sync().list_prompts(page, connected.options); }));
    });
}

mcp_status mcp_client_read_resource(mcp_client* client, const char* uri, char** result_json) {
    return c_api::guard([&] {
        c_api::require_argument(result_json != nullptr, "result_json");
        *result_json = nullptr;
        const c_api::Session connected = c_api::session(client);
        const std::string resource(c_api::text_argument(uri, "uri"));
        *result_json = c_api::result_text(c_api::sent(connected, [&] {
            return connected.client.sync().read_resource(resource, connected.options);
        }));
    });
}

mcp_status mcp_client_get_prompt(mcp_client* client, const char* name, const char* arguments_json,
                                 char** result_json) {
    return c_api::guard([&] {
        c_api::require_argument(result_json != nullptr, "result_json");
        *result_json = nullptr;
        const c_api::Session connected = c_api::session(client);
        const std::string prompt(c_api::text_argument(name, "name"));
        std::map<std::string, std::string> arguments;
        if (arguments_json != nullptr) {
            arguments = c_api::argument_as<std::map<std::string, std::string>>(
                c_api::parse_argument(arguments_json, "arguments_json"), "arguments_json");
        }
        *result_json = c_api::result_text(c_api::sent(connected, [&] {
            return connected.client.sync().get_prompt(prompt, arguments, connected.options);
        }));
    });
}

mcp_status mcp_client_close(mcp_client* client) {
    return c_api::guard([&] {
        auto& state = c_api::checked(client);
        state.closed.store(true);
        const std::scoped_lock lock(state.mutex);
        if (state.client) {
            state.client->close();
        }
    });
}

mcp_status mcp_elicitation_accept(mcp_elicitation* request, const char* content_json) {
    return c_api::guard([&] {
        auto& form = c_api::unanswered(request);
        c_api::require_argument(content_json != nullptr, "content_json");
        nlohmann::json content = c_api::parse_argument(content_json, "content_json");
        if (!content.is_object()) {
            throw c_api::StatusError(MCP_INVALID_ARGUMENT, "content_json must be a JSON object");
        }
        try {
            const auto checked_content =
                mcp::validate_elicitation_content(form.requested_schema, content);
            if (!checked_content.valid) {
                throw c_api::StatusError(MCP_INVALID_ANSWER,
                                         "The content does not match the requested schema: " +
                                             mcp::describe_violations(checked_content));
            }
        } catch (const mcp::SchemaError&) {
            // The server asked with a schema the SDK cannot use, which leaves the content
            // unchecked, as mcp::Client does.
        }
        form.answer = mcp::ElicitResult{
            .action = mcp::ElicitAction::eAccept,
            .content = std::move(content),
            .meta = std::nullopt,
        };
    });
}

mcp_status mcp_elicitation_decline(mcp_elicitation* request) {
    return c_api::guard([&] {
        c_api::unanswered(request).answer = mcp::ElicitResult{
            .action = mcp::ElicitAction::eDecline,
            .content = std::nullopt,
            .meta = std::nullopt,
        };
    });
}

mcp_status mcp_elicitation_cancel(mcp_elicitation* request) {
    return c_api::guard([&] {
        c_api::unanswered(request).answer = mcp::ElicitResult{
            .action = mcp::ElicitAction::eCancel,
            .content = std::nullopt,
            .meta = std::nullopt,
        };
    });
}

}  // extern "C"
