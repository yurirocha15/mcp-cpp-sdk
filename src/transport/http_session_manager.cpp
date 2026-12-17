#include "accept_retry.hpp"
#include "mcp/detail/async/strand_executor.hpp"
#include "mcp/detail/constants.hpp"
#include "mcp/detail/deprecation_reporter.hpp"
#include "mcp/detail/json/jsonrpc_envelope.hpp"
#include "mcp/detail/json/peer_json.hpp"
#include "mcp/detail/net/beast_string.hpp"
#include "mcp/detail/net/connection.hpp"
#include "mcp/detail/net/tls.hpp"
#include "mcp/detail/protocol/modern_methods.hpp"
#include "mcp/detail/server/run_control.hpp"
#include "mcp/detail/transport/host_policy.hpp"
#include "mcp/detail/transport/http_acceptor.hpp"
#include "mcp/detail/transport/http_limits.hpp"
#include "mcp/detail/transport/http_request_metadata.hpp"
#include "mcp/detail/transport/manager_run.hpp"
#include "mcp/detail/transport/principal.hpp"
#include "mcp/detail/transport/session_pipe.hpp"
#include "modern_exchange.hpp"
#include "scope_challenge.hpp"
#include "sse_legacy_server.hpp"
#include "tls_accept.hpp"

#include <mcp/core/async.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/detail/json_dump.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/http_beast.hpp>
#include <mcp/transport/http_session_manager.hpp>
#include <mcp/transport/tls.hpp>
#include "mcp/detail/text/secure_random.hpp"

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/execution/context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/query.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace methods = mcp::constants::methods;
namespace http_server = mcp::constants::http_server;

namespace mcp {

namespace beast = boost::beast;
namespace http = boost::beast::http;

namespace detail_session_mgr {

struct PendingResponse {
    std::shared_ptr<boost::asio::steady_timer> ready_timer;
    std::optional<std::string> response_body;
    /// Events of this POST's stream the connection serving it has not taken yet.
    SseEventList stream_events;
    bool response_ready{false};
    /// Names the stream that answers this POST in the session's event store.
    std::string stream;
    /// Which connection serves the stream: a resume takes it over from the one before.
    std::uint64_t generation{0};
    /// No connection serves the stream; its events wait in the event store for a resume.
    bool detached{false};
};

struct PendingResult {
    std::optional<std::string> response_body;
    SseEventList stream_events;
};

struct SessionRuntime;

/// A stream of a session of protocol revision 2025-11-25 or earlier that a connection writes as
/// its events come: the answer to a POST, or the stream a GET opened.
struct LegacyStream {
    std::shared_ptr<SessionRuntime> session;
    /// The key of the POST's request, or empty for the GET stream.
    std::string request_key;
    /// The PendingResponse::generation or SessionRuntime::get_generation this connection serves.
    std::uint64_t generation{0};
    /// Woken, on the connection's strand, when the stream has something new.
    std::shared_ptr<boost::asio::steady_timer> signal;
    /// Events to write before any other: those a resumed stream missed, or the priming event of
    /// the GET stream.
    SseEventList replay;
    /// The priming event of a POST's stream, written ahead of the first event the stream carries,
    /// so that a POST answered at once still gets one complete response.
    SseEventList priming;
    /// The `retry` field of the stream's first event, LegacyStreamOptions::sse_retry for a primed
    /// stream.
    std::optional<std::chrono::milliseconds> retry;
    /// Opens the stream at once rather than at its first event, as a GET does.
    bool open_at_once{false};
    /// The bytes of `replay` that the request's budget lease holds, given back once written.
    std::size_t replay_charge{0};
};

struct SessionRuntime {
    std::string session_id;
    /// The principal of the request that created the session. Only it may use the session.
    std::string principal;

    /// What the session's Server reads the client's messages from and writes its own to.
    std::shared_ptr<detail::SessionPipe> pipe;

    mutable std::mutex protocol_mutex;
    std::string negotiated_protocol_version{
        std::string(mcp::constants::protocol::g_LATEST_LEGACY_PROTOCOL_VERSION),
    };

    mutable std::mutex response_mutex;
    EventStore event_store;

    std::unordered_map<std::string, PendingResponse> pending_responses;
    /// Messages sent while several POSTs wait, without an id yet: each is stored, and given its
    /// id, once the next answer names the stream it travels on.
    std::vector<std::string> unassigned_stream_events;
    /// Counts the streams of this session, to name each one.
    std::uint64_t streams{0};

    /// The stream a GET opened, for messages that belong to no request: its name in the event
    /// store (empty until a GET opens it), the timer that wakes the connection serving it (null
    /// while none does), the events that connection has not taken yet, and which connection serves
    /// it.
    std::string get_stream;
    std::shared_ptr<boost::asio::steady_timer> get_timer;
    SseEventList get_events;
    std::uint64_t get_generation{0};
    /// Messages sent while no GET stream was open and no request waited, for the stream the first
    /// GET opens, and the bytes they hold, which are counted in `budget`.
    std::vector<std::string> held_get_messages;
    std::size_t held_get_bytes{0};
    std::shared_ptr<detail::HttpListenerBudget> budget;
    /// The session is over, and so are its streams.
    bool ended{false};

    /// A response has succeeded on this session, so its initialize did.
    std::atomic<bool> established{false};
    /// When a request last named this session, as a steady_clock count.
    std::atomic<std::chrono::steady_clock::rep> last_used{
        std::chrono::steady_clock::now().time_since_epoch().count()};

    void touch() {
        last_used.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                        std::memory_order_relaxed);
    }

    [[nodiscard]] bool idle_for(std::chrono::milliseconds timeout) {
        const std::chrono::steady_clock::duration used{last_used.load(std::memory_order_relaxed)};
        if (std::chrono::steady_clock::now().time_since_epoch() - used < timeout) {
            return false;
        }
        std::scoped_lock lock(response_mutex);
        return pending_responses.empty();
    }

    SessionRuntime(std::string id, std::size_t event_store_capacity, std::size_t event_store_max_bytes)
        : session_id(std::move(id)), event_store(event_store_capacity, event_store_max_bytes) {}

    SessionRuntime(const SessionRuntime&) = delete;
    SessionRuntime& operator=(const SessionRuntime&) = delete;
    ~SessionRuntime() {
        if (budget && held_get_bytes != 0) {
            budget->bytes.fetch_sub(held_get_bytes, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] std::string protocol_version() const {
        std::scoped_lock lock(protocol_mutex);
        return negotiated_protocol_version;
    }

    void set_protocol_version(std::string version) {
        std::scoped_lock lock(protocol_mutex);
        negotiated_protocol_version = std::move(version);
    }
};

inline std::string generate_session_id() { return detail::generate_secure_session_id(); }

/// Whether @p message is one a client sends to finish what a request in flight started: its answer
/// to a request of the server, or a notification such as notifications/cancelled.
inline bool is_reply_or_notification(const nlohmann::json& message) {
    return message.is_object() && (!message.contains("method") || !message.contains("id"));
}

/// Whether @p message is a notifications/cancelled that names a request.
inline bool is_cancellation(const nlohmann::json& message) {
    if (!message.is_object() || message.contains("id") || !message.contains("params")) {
        return false;
    }
    const auto method = message.find("method");
    if (method == message.end() || !method->is_string() ||
        method->get_ref<const std::string&>() != methods::g_NOTIFICATIONS_CANCELLED) {
        return false;
    }
    const auto& params = message.at("params");
    return params.is_object() && params.contains("requestId");
}

/// Whether @p message is a 2026-07-28 request that resumes an earlier round: its params carry the
/// requestState the server returned with a question.
inline bool resumes_earlier_round(const nlohmann::json& message) {
    if (!message.is_object() || !message.contains("params")) {
        return false;
    }
    const auto& params = message.at("params");
    return params.is_object() && params.contains("requestState");
}

/// Whether a draining endpoint serves @p request: a POST that holds only answers to the server's
/// requests, notifications and rounds that resume earlier requests, or a DELETE that ends a
/// session. Every other request begins new work, which the drain refuses.
inline bool served_while_draining(const detail::IncomingRequest& request) {
    if (request.method() == http::verb::delete_) {
        return true;
    }
    if (request.method() != http::verb::post) {
        return false;
    }
    const auto body = detail::parse_peer_json(request.body());
    if (!body.is_array()) {
        return is_reply_or_notification(body) || resumes_earlier_round(body);
    }
    for (const auto& message : body) {
        if (!is_reply_or_notification(message) && !resumes_earlier_round(message)) {
            return false;
        }
    }
    return !body.empty();
}

inline bool is_initialize_request(const nlohmann::json& request_json) {
    return request_json.is_object() && request_json.contains("method") &&
           request_json.at("method").is_string() &&
           request_json.at("method").get<std::string>() == methods::g_INITIALIZE;
}

inline std::optional<std::string> initialize_protocol_version(const nlohmann::json& request_json) {
    if (!request_json.is_object() || !request_json.contains("params") ||
        !request_json.at("params").is_object()) {
        return std::nullopt;
    }

    const auto& params = request_json.at("params");
    if (!params.contains("protocolVersion") || !params.at("protocolVersion").is_string()) {
        return std::nullopt;
    }

    return params.at("protocolVersion").get<std::string>();
}

inline std::string_view protocol_header_value(const detail::RequestHead::const_iterator& header_it) {
    return {header_it->value().data(), header_it->value().size()};
}

/// Whether a request on a session may name @p version in MCP-Protocol-Version: the version the
/// session negotiated, or any other version initialize can negotiate, as the TypeScript, Go and
/// Rust SDKs accept.
inline bool session_accepts_version(std::string_view version, std::string_view negotiated) {
    return version == negotiated || is_legacy_protocol_version(version);
}

inline StringResponse make_json_response(const detail::RequestHead& request, http::status status_code,
                                         std::string body) {
    StringResponse response{status_code, request.version()};
    response.set(http::field::server, "mcp-cpp-sdk");
    response.set(http::field::content_type, "application/json");
    response.keep_alive(detail::keeps_alive(request));
    response.body() = std::move(body);
    response.prepare_payload();
    return response;
}

inline StringResponse make_error_response(const detail::RequestHead& request, http::status status_code,
                                          std::string_view error_message) {
    nlohmann::json error_body = nlohmann::json::object();
    error_body["error"] = std::string(error_message);
    return make_json_response(request, status_code, mcp::detail::dump_json(error_body));
}

inline StringResponse make_jsonrpc_error_response(const detail::IncomingRequest& request,
                                                  http::status status_code, int error_code,
                                                  std::string_view error_message) {
    // It names no request, so `id` is left out, as MCP's schema has it.
    nlohmann::json error_body = {
        {"jsonrpc", "2.0"},
        {"error", {{"code", error_code}, {"message", error_message}}},
    };
    return make_json_response(request, status_code, mcp::detail::dump_json(error_body));
}

/// A JSON-RPC error answering the request @p id.
inline StringResponse make_jsonrpc_error_response(const detail::IncomingRequest& request,
                                                  http::status status_code, int error_code,
                                                  std::string_view error_message,
                                                  const nlohmann::json& id) {
    nlohmann::json error_body = {
        {"jsonrpc", "2.0"},
        {"error", {{"code", error_code}, {"message", error_message}}},
        {"id", id},
    };
    return make_json_response(request, status_code, mcp::detail::dump_json(error_body));
}

inline StringResponse make_empty_json_response(const detail::IncomingRequest& request,
                                               http::status status_code) {
    auto response = make_json_response(request, status_code, "");
    response.content_length(0);
    return response;
}

inline StringResponse make_sse_response(const detail::IncomingRequest& request,
                                        const SseEventList& events,
                                        std::optional<std::chrono::milliseconds> retry = std::nullopt) {
    std::string sse_body;
    for (const auto& [id, data] : events) {
        detail::append_sse_event(sse_body, id, data, std::exchange(retry, std::nullopt));
    }
    StringResponse response{http::status::ok, request.version()};
    response.set(http::field::server, "mcp-cpp-sdk");
    response.set(http::field::content_type, "text/event-stream");
    response.set(http::field::cache_control, "no-cache");
    response.keep_alive(request.keep_alive());
    response.body() = std::move(sse_body);
    response.prepare_payload();
    return response;
}

}  // namespace detail_session_mgr

struct StreamableHttpSessionManager::Impl {
    using Connection = detail::Connection;
    using SessionMap =
        std::unordered_map<std::string, std::shared_ptr<detail_session_mgr::SessionRuntime>>;

    std::string host;
    unsigned short port;
    boost::asio::any_io_executor executor;
    /// The executors new connections take in turn; none to serve them on `executor`. Set before
    /// listen().
    std::vector<boost::asio::any_io_executor> connection_executors_;
    /// The connection executor the next connection takes. Touched on listener_strand only.
    std::size_t next_connection_executor_{0};
    boost::asio::any_io_executor tool_executor_;
    boost::asio::strand<boost::asio::any_io_executor> listener_strand;
    boost::asio::steady_timer expiry_timer{listener_strand};
    boost::asio::ip::tcp::acceptor acceptor;

    StreamableHttpSessionManager::ServerFactory factory;
    CustomRequestHandler custom_handler;
    std::size_t event_store_capacity;
    std::size_t event_store_max_bytes;
    std::shared_ptr<std::atomic<bool>> json_only_mode_ = std::make_shared<std::atomic<bool>>(false);
    bool stateless_json_mode_{false};
    bool allow_all_origins_{false};
    std::unordered_set<std::string> allowed_origins_;
    /// Set before listen(); read while serving.
    detail::HostPolicy host_policy_;
    /// The TLS settings of new connections, or null for plain TCP. Guarded by
    /// configuration_mutex_: set_tls() may replace it while listening.
    std::shared_ptr<const TlsServerContext> tls_;
    /// TLS handshakes running, against the context's limit.
    std::atomic<std::size_t> pending_handshakes_{0};
    BearerTokenValidator bearer_token_validator_;
    AsyncBearerTokenValidator async_bearer_token_validator_;
    std::size_t max_request_body_bytes_{http_server::g_DEFAULT_MAX_REQUEST_BODY_BYTES};
    BearerChallengeConfig bearer_challenge_;
    ScopeRequirementProvider scope_requirements_;
    /// Rendered once when the challenge or the metadata changes, so serving a 401 never formats.
    std::string www_authenticate_value_{"Bearer"};
    std::optional<ProtectedResourceMetadataConfig> protected_resource_metadata_;
    std::string protected_resource_metadata_body_;
    /// The resolved serving path: `path` when set, else derived from `resource`.
    std::string protected_resource_metadata_path_;
    std::unordered_set<std::string> unauthenticated_paths_;

    std::atomic<bool> closed{false};
    mutable std::mutex configuration_mutex_;
    bool listening_started_{false};
    /// What a connection is doing, for drain(): between two requests, serving one whose answer is
    /// not completely written, or holding a stream that drain() ends.
    enum class Activity : std::uint8_t {
        eIdle,
        eBusy,
        eStreaming,
    };
    mutable std::mutex connections_mutex_;
    /// Guarded by connections_mutex_, as are the counts below.
    std::unordered_map<std::shared_ptr<Connection>, Activity> active_connections_;
    std::size_t busy_connections_{0};
    std::size_t streaming_connections_{0};
    /// The subscriptions/listen streams this manager carries, which its drain ends.
    std::vector<std::weak_ptr<detail::ModernExchange>> listen_exchanges_;
    /// Set once, by begin_drain().
    std::atomic<bool> draining_{false};
    mutable std::shared_mutex sessions_mutex_;
    SessionMap sessions;
    /// Guarded by configuration_mutex_.
    SessionLimits session_limits;
    /// Guarded by configuration_mutex_.
    HttpConnectionLimits connection_limits_;
    std::shared_ptr<detail::HttpListenerBudget> budget_ =
        std::make_shared<detail::HttpListenerBudget>();
    // Answers every 2026-07-28 request, which belongs to no session. Built from the factory on the
    // first one unless set_modern_server() supplied it, so a peer that needs no session cannot make
    // the factory run per request.
    mutable std::mutex modern_server_mutex_;
    std::shared_ptr<Server> modern_server_;
    std::optional<ServerProtocolPolicy> protocol_policy_;
    // Set by the constructor that takes a Server. The session servers then share that server's
    // registrations and settings, so the protocol policy and the tool executor are set on it once
    // instead of on each server the manager builds.
    Server* served_server_{nullptr};
    // The served server's runs, which listen() joins so that Server::stop() closes this manager and
    // Server::sync() knows the server is served through coroutines.
    std::shared_ptr<detail::RunControl> served_run_control_;
    std::atomic<std::uint64_t> header_mismatch_rejections_{0};
    StreamOptions stream_options_;
    LegacyStreamOptions legacy_stream_options_;
    /// Null when the HTTP+SSE transport is not served. Set before listen().
    std::unique_ptr<detail::LegacySseSessions> legacy_sse_;
    std::shared_ptr<detail::StreamCounters> stream_counters_ =
        std::make_shared<detail::StreamCounters>();

    /// A request handled by handle_request: a complete response, the answer to a 2026-07-28
    /// request that serve_modern_exchange writes as it is produced, or a stream of a legacy session
    /// that serve_legacy_stream writes as its events come.
    using Reply = std::variant<StringResponse, std::shared_ptr<detail::ModernExchange>,
                               std::shared_ptr<detail_session_mgr::LegacyStream>,
                               std::shared_ptr<detail::LegacySseSession>>;

    Impl(const boost::asio::any_io_executor& exec, std::string host_arg, unsigned short port_arg,
         StreamableHttpSessionManager::ServerFactory factory_arg, std::size_t capacity,
         std::size_t max_bytes)
        : host(std::move(host_arg)),
          port(port_arg),
          executor(exec),
          listener_strand(boost::asio::make_strand(exec)),
          acceptor(listener_strand),
          factory(std::move(factory_arg)),
          event_store_capacity(capacity),
          event_store_max_bytes(max_bytes) {
        budget_->bytes_limit.store(connection_limits_.max_request_bytes, std::memory_order_relaxed);
        detail::open_http_acceptor(acceptor, host, port);

        boost::system::error_code ec;
        const auto bound = acceptor.local_endpoint(ec);
        if (ec) {
            throw TransportError(TransportError::Kind::eConnect,
                                 "Failed to query HTTP acceptor endpoint: " + ec.message(), ec);
        }
        port = bound.port();
    }

    void ensure_configurable() const {
        if (listening_started_ || closed.load(std::memory_order_acquire)) {
            throw std::logic_error(
                "StreamableHttpSessionManager configuration must be set before listen()");
        }
    }

    bool begin_listening() {
        std::scoped_lock lock(configuration_mutex_);
        if (closed.load(std::memory_order_acquire)) {
            return false;
        }
        if (listening_started_) {
            throw std::logic_error("StreamableHttpSessionManager::listen() may only be called once");
        }
        if (scope_requirements_ && !bearer_token_validator_ && !async_bearer_token_validator_) {
            throw std::logic_error(
                "StreamableHttpSessionManager::set_scope_requirements() needs a token validator: "
                "call set_bearer_token_validator() or set_async_bearer_token_validator()");
        }
        // A policy set on the served server itself holds for the HTTP side too, as one set here.
        if (served_server_ != nullptr && !protocol_policy_) {
            auto policy = served_server_->protocol_policy();
            if (policy != ServerProtocolPolicy{}) {
                protocol_policy_ = std::move(policy);
            }
        }
        listening_started_ = true;
        return true;
    }

    static void close_connection_now(const std::shared_ptr<Connection>& connection) {
        boost::system::error_code ignored;
        (void)connection->socket().cancel(ignored);
        (void)connection->socket().shutdown(boost::asio::ip::tcp::socket::shutdown_both, ignored);
        (void)connection->socket().close(ignored);
    }

    static void request_connection_close(const std::shared_ptr<Connection>& connection) {
        boost::asio::post(connection->get_executor(),
                          [connection] { close_connection_now(connection); });
    }

    bool register_connection(const std::shared_ptr<Connection>& connection) {
        std::scoped_lock lock(connections_mutex_);
        if (closed.load(std::memory_order_acquire)) {
            return false;
        }
        active_connections_.emplace(connection, Activity::eIdle);
        return true;
    }

    void unregister_connection(const std::shared_ptr<Connection>& connection) {
        std::scoped_lock lock(connections_mutex_);
        const auto it = active_connections_.find(connection);
        if (it == active_connections_.end()) {
            return;
        }
        set_activity(it->second, Activity::eIdle);
        active_connections_.erase(it);
    }

    /// Moves @p activity to @p next and keeps the counts. Called with connections_mutex_ held.
    void set_activity(Activity& activity, Activity next) {
        if (activity == Activity::eBusy) {
            --busy_connections_;
        } else if (activity == Activity::eStreaming) {
            --streaming_connections_;
        }
        if (next == Activity::eBusy) {
            ++busy_connections_;
        } else if (next == Activity::eStreaming) {
            ++streaming_connections_;
        }
        activity = next;
    }

    /// Marks @p connection as serving a request, from the moment its headers are read.
    void begin_request(const std::shared_ptr<Connection>& connection) {
        std::scoped_lock lock(connections_mutex_);
        const auto it = active_connections_.find(connection);
        if (it != active_connections_.end()) {
            set_activity(it->second, Activity::eBusy);
        }
    }

    /// Marks @p connection as holding a stream that drain() ends, so it no longer counts as
    /// serving a request. @p listen is the subscriptions/listen exchange the stream carries, if any.
    void begin_stream(const std::shared_ptr<Connection>& connection,
                      const std::shared_ptr<detail::ModernExchange>& listen = nullptr) {
        std::scoped_lock lock(connections_mutex_);
        const auto it = active_connections_.find(connection);
        if (it != active_connections_.end()) {
            set_activity(it->second, Activity::eStreaming);
        }
        if (listen) {
            std::erase_if(listen_exchanges_, [](const std::weak_ptr<detail::ModernExchange>& held) {
                return held.expired();
            });
            listen_exchanges_.push_back(listen);
        }
    }

    /// Marks @p connection as between requests.
    void end_request(const std::shared_ptr<Connection>& connection) {
        std::scoped_lock lock(connections_mutex_);
        const auto it = active_connections_.find(connection);
        if (it != active_connections_.end()) {
            set_activity(it->second, Activity::eIdle);
        }
    }

    /// Marks the connection idle when a pass of its request loop ends.
    class RequestScope {
       public:
        RequestScope(Impl& impl, const std::shared_ptr<Connection>& connection)
            : impl_(impl), connection_(connection) {}
        ~RequestScope() { impl_.end_request(connection_); }
        RequestScope(const RequestScope&) = delete;
        RequestScope& operator=(const RequestScope&) = delete;
        RequestScope(RequestScope&&) = delete;
        RequestScope& operator=(RequestScope&&) = delete;

       private:
        Impl& impl_;
        std::shared_ptr<Connection> connection_;
    };

    void close_active_connections() {
        std::vector<std::shared_ptr<Connection>> connections;
        {
            std::scoped_lock lock(connections_mutex_);
            connections.reserve(active_connections_.size());
            for (const auto& [connection, activity] : active_connections_) {
                (void)activity;
                connections.push_back(connection);
            }
        }
        for (const auto& connection : connections) {
            request_connection_close(connection);
        }
    }

    /// Starts the drain once: new work is refused and the open streams are ended.
    static void begin_drain(const std::shared_ptr<Impl>& impl) {
        if (impl->draining_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        impl->end_streams_for_drain();
    }

    /// Ends the subscriptions/listen streams, as Server::close_subscriptions() does, and wakes the
    /// legacy GET streams, which finish when they see the drain.
    void end_streams_for_drain() {
        std::vector<std::shared_ptr<detail::ModernExchange>> listening;
        {
            std::scoped_lock lock(connections_mutex_);
            for (const auto& held : listen_exchanges_) {
                if (auto exchange = held.lock()) {
                    listening.push_back(std::move(exchange));
                }
            }
        }
        for (const auto& exchange : listening) {
            exchange->end_stream();
        }
        std::vector<std::shared_ptr<boost::asio::steady_timer>> timers;
        {
            std::shared_lock lock(sessions_mutex_);
            for (const auto& [id, session] : sessions) {
                (void)id;
                std::scoped_lock session_lock(session->response_mutex);
                if (session->get_timer) {
                    timers.push_back(session->get_timer);
                }
            }
        }
        for (const auto& timer : timers) {
            signal_timer(timer);
        }
        // An HTTP+SSE stream ends once its session has no request left to answer.
        if (legacy_sse_) {
            legacy_sse_->end_idle();
        }
    }

    /// The requests whose answer is not completely written, except the streams of begin_stream(),
    /// the 2026-07-28 handlers parked while their client answers a question, and the HTTP+SSE
    /// sessions that owe their client an answer or a write.
    std::size_t requests_in_flight() const {
        std::size_t parked = 0;
        {
            std::scoped_lock lock(modern_server_mutex_);
            if (modern_server_) {
                parked = modern_server_->mrtr_stats().parked;
            }
        }
        const std::size_t legacy_working = legacy_sse_ ? legacy_sse_->working() : 0;
        std::scoped_lock lock(connections_mutex_);
        return busy_connections_ + parked + legacy_working;
    }

    /// Whether a connection holds a stream that begin_drain() ends.
    bool holds_streams() const {
        std::scoped_lock lock(connections_mutex_);
        return streaming_connections_ != 0;
    }

    /// A Server from the factory, with the protocol policy applied when one is set.
    std::unique_ptr<Server> build_server(const boost::asio::any_io_executor& server_executor) const {
        auto server = factory(server_executor);
        if (served_server_ != nullptr) {
            // Shares the served server's settings, which the setters changed already.
            return server;
        }
        if (server && protocol_policy_) {
            server->set_protocol_policy(*protocol_policy_);
        }
        // The server's own work runs on the HTTP executor; only a tool handler, which may block,
        // moves to the tool executor.
        if (server && (tool_executor_ != nullptr)) {
            server->set_handler_executor(tool_executor_);
        }
        return server;
    }

    std::shared_ptr<Server> modern_server() {
        std::scoped_lock lock(modern_server_mutex_);
        if (!modern_server_) {
            modern_server_ = build_server(executor);
        }
        return modern_server_;
    }

    /// The executor a connection served on @p conn_strand was given: `executor`, unless
    /// set_connection_executors() named others.
    [[nodiscard]] boost::asio::any_io_executor loop_of_connection(
        const boost::asio::any_io_executor& conn_strand) const {
        if (connection_executors_.empty()) {
            return executor;
        }
        const auto& context = boost::asio::query(conn_strand, boost::asio::execution::context);
        for (const auto& loop : connection_executors_) {
            if (&boost::asio::query(loop, boost::asio::execution::context) == &context) {
                return loop;
            }
        }
        return executor;
    }

    std::shared_ptr<detail_session_mgr::SessionRuntime> create_session(
        std::string principal, const boost::asio::any_io_executor& loop) {
        if (closed.load(std::memory_order_acquire)) {
            return nullptr;
        }

        auto session_id = detail_session_mgr::generate_session_id();

        // On the strand of the connection that created the session, a handler that blocks would
        // hold up every other session created on that connection.
        auto session_strand = detail::make_strand_executor(loop);
        auto server = build_server(loop);

        auto runtime = std::make_shared<detail_session_mgr::SessionRuntime>(
            session_id, event_store_capacity, event_store_max_bytes);
        runtime->principal = std::move(principal);
        runtime->budget = budget_;
        // What the server writes is routed as it is written; the pipe holds the session weakly,
        // so a session the client ended routes nothing more.
        const std::weak_ptr<detail_session_mgr::SessionRuntime> weak_runtime = runtime;
        runtime->pipe = std::make_shared<detail::SessionPipe>(
            [weak_runtime, json_only = json_only_mode_,
             max_queued = stream_options_.max_queued_notifications,
             max_queued_bytes = stream_options_.max_queued_bytes,
             counters = stream_counters_](std::string message, const std::string* related_request) {
                if (auto session = weak_runtime.lock()) {
                    dispatch_response_to_pending(
                        session.get(), std::move(message), json_only->load(std::memory_order_acquire),
                        related_request, max_queued, max_queued_bytes, *counters);
                }
            },
            [weak_runtime] {
                if (auto session = weak_runtime.lock()) {
                    end_streams(*session);
                }
            },
            detail::SessionPipe::WriteGate{}, runtime->principal);
        runtime->pipe->serve(std::move(server), session_strand);

        std::size_t max_sessions = 0;
        {
            std::scoped_lock lock(configuration_mutex_);
            max_sessions = session_limits.max_sessions;
        }
        {
            std::unique_lock lock(sessions_mutex_);
            if (closed.load(std::memory_order_acquire)) {
                runtime->pipe->close();
                return nullptr;
            }
            // at_session_limit() checked before the session was built, without this lock, so
            // initializes that arrive together on several threads can all pass it.
            if (sessions.size() + legacy_session_count() >= max_sessions) {
                runtime->pipe->close();
                return nullptr;
            }
            sessions.emplace(session_id, runtime);
        }
        return runtime;
    }

    std::shared_ptr<detail_session_mgr::SessionRuntime> find_session(const std::string& session_id) {
        std::shared_lock lock(sessions_mutex_);
        auto it = sessions.find(session_id);
        if (it == sessions.end()) {
            return nullptr;
        }
        it->second->touch();
        return it->second;
    }

    bool at_session_limit() const {
        SessionLimits limits;
        {
            std::scoped_lock lock(configuration_mutex_);
            limits = session_limits;
        }
        std::shared_lock lock(sessions_mutex_);
        return sessions.size() + legacy_session_count() >= limits.max_sessions;
    }

    /// Counts against SessionLimits::max_sessions with the Streamable HTTP sessions. Call with
    /// sessions_mutex_ held; the HTTP+SSE table's lock is only ever taken inside it.
    [[nodiscard]] std::size_t legacy_session_count() const {
        return legacy_sse_ ? legacy_sse_->size() : 0;
    }

    /// Ends the sessions nobody has used for the idle timeout, as a client may leave without a
    /// DELETE. Runs for as long as the manager listens.
    static Task<void> expire_idle_sessions(std::shared_ptr<Impl> impl) {
        for (;;) {
            SessionLimits limits;
            {
                std::scoped_lock lock(impl->configuration_mutex_);
                limits = impl->session_limits;
            }
            constexpr auto g_longest_sweep = std::chrono::seconds(30);
            constexpr auto g_shortest_sweep = std::chrono::milliseconds(10);
            const auto sweep = limits.idle_timeout > std::chrono::milliseconds::zero()
                                   ? std::chrono::milliseconds(limits.idle_timeout / 4)
                                   : std::chrono::milliseconds(g_longest_sweep);
            impl->expiry_timer.expires_after(
                std::clamp<std::chrono::milliseconds>(sweep, g_shortest_sweep, g_longest_sweep));
            boost::system::error_code ignored;
            co_await impl->expiry_timer.async_wait(
                boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
            if (impl->closed.load(std::memory_order_acquire)) {
                co_return;
            }
            if (limits.idle_timeout <= std::chrono::milliseconds::zero()) {
                continue;
            }
            std::vector<std::string> idle;
            {
                std::shared_lock lock(impl->sessions_mutex_);
                for (const auto& [id, session] : impl->sessions) {
                    if (session->idle_for(limits.idle_timeout)) {
                        idle.push_back(id);
                    }
                }
            }
            for (const auto& id : idle) {
                impl->destroy_session(id);
            }
        }
    }

    void destroy_session(const std::string& session_id) {
        std::shared_ptr<detail_session_mgr::SessionRuntime> session;
        {
            std::unique_lock lock(sessions_mutex_);
            auto it = sessions.find(session_id);
            if (it == sessions.end()) {
                return;
            }
            session = std::move(it->second);
            sessions.erase(it);
        }

        end_streams(*session);
        if (session->pipe) {
            session->pipe->close();
        }
    }

    /// Ends every stream of @p session: a POST still waiting is answered with an error, and the
    /// GET stream closes.
    static void end_streams(detail_session_mgr::SessionRuntime& session) {
        std::vector<std::shared_ptr<boost::asio::steady_timer>> timers;
        {
            std::scoped_lock lock(session.response_mutex);
            timers.reserve(session.pending_responses.size() + 1);
            for (auto& [key, pending] : session.pending_responses) {
                (void)key;
                pending.response_ready = true;
                timers.push_back(pending.ready_timer);
            }
            session.ended = true;
            if (session.get_timer) {
                timers.push_back(session.get_timer);
            }
        }
        for (const auto& timer : timers) {
            signal_timer(timer);
        }
    }

    /// A session belongs to the principal that created it, when a validator checks the tokens.
    /// Without one the Authorization header is not checked here, and a client may change it.
    bool session_belongs_to(const detail_session_mgr::SessionRuntime& session,
                            const std::string& principal) const {
        return (!bearer_token_validator_ && !async_bearer_token_validator_) ||
               session.principal == principal;
    }

    HttpConnectionLimits current_connection_limits() const {
        std::scoped_lock lock(configuration_mutex_);
        return connection_limits_;
    }

    std::shared_ptr<const TlsServerContext> current_tls() const {
        std::scoped_lock lock(configuration_mutex_);
        return tls_;
    }

    Task<void> handle_connection(const std::shared_ptr<Connection>& connection,
                                 boost::asio::any_io_executor conn_strand,
                                 std::chrono::milliseconds handshake_timeout) {
        namespace beast = boost::beast;

        auto& stream = *connection;
        if (stream.is_tls()) {
            const bool accepted = co_await detail::accept_tls_for_listener(
                stream, conn_strand, handshake_timeout, pending_handshakes_);
            if (!accepted) {
                co_return;
            }
        }
        // A connection whose local address cannot be read is treated as a loopback one, so the
        // stricter Host rule applies.
        boost::system::error_code endpoint_error;
        const auto local_endpoint = stream.socket().local_endpoint(endpoint_error);
        const bool loopback_connection = endpoint_error || detail::is_loopback_endpoint(local_endpoint);
        beast::flat_buffer request_buffer;
        // Holds the fields of the request being served, until the next request is read.
        detail::HeaderArena header_arena;
        std::unique_ptr<Server> stateless_server;
        // Set once a watch has read the client's end of the stream. That end is consumed: a later
        // read on this connection would wait for an event that already happened.
        bool client_finished_sending = false;
        // The start line and fields of the answer being written, kept for the next answer.
        std::vector<char> response_head;
        // The principal the bearer token validator named for the request being served.
        std::optional<std::string> principal_id;
        // The scopes the bearer token validator reported for the request being served.
        std::optional<std::vector<std::string>> token_scopes;
        const detail::RefuseBeforeBody refuse =
            [this, connection, &principal_id, &token_scopes, loopback_connection](
                const detail::RequestHead& head) -> Task<std::optional<StringResponse>> {
            begin_request(connection);
            co_return co_await refuse_before_body(head, principal_id, token_scopes,
                                                  loopback_connection);
        };

        for (;;) {
            const RequestScope serving(*this, connection);
            const auto limits = current_connection_limits();
            principal_id.reset();
            token_scopes.reset();
            auto parser = detail::make_request_parser(header_arena);
            parser.body_limit(max_request_body_bytes_);
            detail::BudgetLease bytes(budget_->bytes, limits.max_request_bytes);
            if (client_finished_sending) {
                if (!co_await detail::read_buffered_request(stream, request_buffer, parser, bytes,
                                                            refuse)) {
                    break;
                }
            } else if (!co_await detail::read_request_within_limits(stream, request_buffer, parser,
                                                                    limits, max_request_body_bytes_,
                                                                    bytes, refuse)) {
                break;
            }
            detail::IncomingRequest request = detail::take_request(parser);

            if (closed.load(std::memory_order_acquire)) {
                break;
            }
            if (draining_.load(std::memory_order_acquire) &&
                !detail_session_mgr::served_while_draining(request)) {
                auto refused = detail_session_mgr::make_error_response(
                    request, http::status::service_unavailable, "Server is shutting down");
                refused.keep_alive(false);
                co_await detail::write_response_within_limits(stream, refused, limits, response_head);
                break;
            }

            detail::BudgetLease slot(budget_->requests, limits.max_requests);
            if (!slot.grow_to(1)) {
                auto busy = detail_session_mgr::make_error_response(
                    request, http::status::service_unavailable, "Too many requests");
                const bool keep_alive = busy.keep_alive();
                co_await http::async_write(stream, busy, boost::asio::use_awaitable);
                if (!keep_alive) {
                    break;
                }
                continue;
            }
            auto reply = co_await handle_request(request, conn_strand, stateless_server, bytes,
                                                 std::move(principal_id), token_scopes);
            if (closed.load(std::memory_order_acquire)) {
                if (auto* exchange = std::get_if<1>(&reply)) {
                    (*exchange)->abandon();
                }
                break;
            }
            if (auto* exchange = std::get_if<1>(&reply)) {
                if ((*exchange)->long_lived) {
                    begin_stream(connection, *exchange);
                }
                const detail::ModernServing serving{
                    .closed = closed,
                    .options = stream_options_,
                    .counters = *stream_counters_,
                    .header_mismatch_rejections = header_mismatch_rejections_,
                    .limits = limits,
                    .draining = &draining_,
                };
                const bool keep_serving = co_await detail::serve_modern_exchange(
                    stream, request_buffer, request, *exchange, client_finished_sending, serving,
                    response_head);
                if (!keep_serving) {
                    break;
                }
                continue;
            }
            if (auto* legacy = std::get_if<2>(&reply)) {
                if ((*legacy)->request_key.empty()) {
                    begin_stream(connection);
                }
                if (!co_await serve_legacy_stream(stream, request, *legacy, bytes, slot)) {
                    break;
                }
                continue;
            }
            if (auto* sse_session = std::get_if<3>(&reply)) {
                // The stream is not a request in flight; the session's own requests are.
                begin_stream(connection);
                co_await legacy_sse_->serve(stream, request, *sse_session,
                                            stream_options_.keepalive_interval, closed, slot);
                break;
            }
            auto& response = std::get<0>(reply);
            // A draining endpoint ends the connection after this answer.
            if (draining_.load(std::memory_order_acquire)) {
                response.keep_alive(false);
            }
            const bool keep_connection_alive = response.keep_alive();
            if (!co_await detail::write_response_within_limits(stream, response, limits,
                                                               response_head) ||
                !keep_connection_alive) {
                break;
            }
        }

        detail::finish_sending(stream);
    }

    /// @brief Render the challenge a 401 will carry, borrowing the metadata URL when unset.
    std::string render_challenge(const BearerChallengeConfig& challenge) const {
        auto effective = challenge;
        if (effective.resource_metadata.empty() && protected_resource_metadata_.has_value()) {
            effective.resource_metadata =
                protected_resource_metadata_url(*protected_resource_metadata_);
        }
        return format_www_authenticate(effective);
    }

    /// The `403` that answers a request whose token lacks a scope it needs, the `500` for a provider
    /// that failed to decide, or nothing when the request may be served.
    std::optional<StringResponse> check_request_scopes(
        const detail::IncomingRequest& request, const nlohmann::json& request_json,
        const std::optional<std::vector<std::string>>& token_scopes) const {
        const auto check = detail::check_request_scopes(scope_requirements_, token_scopes, request_json,
                                                        bearer_challenge_);
        if (check.outcome == detail::ScopeCheck::Outcome::eFailed) {
            return detail_session_mgr::make_error_response(request, http::status::internal_server_error,
                                                           "Scope requirement check failed");
        }
        if (check.outcome == detail::ScopeCheck::Outcome::eAllowed) {
            return std::nullopt;
        }
        auto response = detail_session_mgr::make_error_response(request, http::status::forbidden,
                                                                "Insufficient scope");
        response.set(http::field::www_authenticate, render_challenge(check.challenge));
        return response;
    }

    bool is_unauthenticated_path(const detail::RequestHead& request) const {
        if (unauthenticated_paths_.empty()) {
            return false;
        }
        const auto path = http_request_path(detail::to_std_string_view(request.target()));
        return unauthenticated_paths_.contains(std::string(path));
    }

    /// @brief Answer a GET for the configured RFC 9728 document, which needs no bearer token.
    std::optional<StringResponse> serve_protected_resource_metadata(
        const detail::RequestHead& request) const {
        if (!protected_resource_metadata_.has_value() || request.method() != http::verb::get) {
            return std::nullopt;
        }
        if (http_request_path(detail::to_std_string_view(request.target())) !=
            protected_resource_metadata_path_) {
            return std::nullopt;
        }
        return detail_session_mgr::make_json_response(request, http::status::ok,
                                                      protected_resource_metadata_body_);
    }

    static std::string_view request_authorization(const detail::RequestHead& request) {
        const auto authorization_it = request.find(http::field::authorization);
        if (authorization_it == request.end()) {
            return {};
        }
        return detail::to_std_string_view(authorization_it->value());
    }

    /// Host, Origin and bearer checks: they need only the headers, so a request they refuse never
    /// has its body read. Sets @p principal_id to the principal the validator names, if it names
    /// one.
    Task<std::optional<StringResponse>> refuse_before_body(
        const detail::RequestHead& request, std::optional<std::string>& principal_id,
        std::optional<std::vector<std::string>>& token_scopes, bool loopback_connection) const {
        // A closed transport answers nothing more, so a request is not worth a token check.
        if (closed.load(std::memory_order_acquire)) {
            co_return std::nullopt;
        }
        std::optional<std::string_view> host;
        if (request.count(http::field::host) == 1) {
            host = detail::to_std_string_view(request[http::field::host]);
        }
        if (!host_policy_.allows(host, loopback_connection)) {
            co_return detail_session_mgr::make_error_response(request, http::status::forbidden,
                                                              "Host not allowed");
        }
        const auto origin_it = request.find(http::field::origin);
        if (origin_it != request.end() && !allow_all_origins_ &&
            !allowed_origins_.contains(std::string(origin_it->value()))) {
            co_return detail_session_mgr::make_error_response(request, http::status::forbidden,
                                                              "Origin not allowed");
        }

        const bool unauthenticated_path =
            is_unauthenticated_path(request) || serve_protected_resource_metadata(request).has_value();
        if (!unauthenticated_path && (bearer_token_validator_ || async_bearer_token_validator_)) {
            const auto token = http_bearer_token(request_authorization(request));
            // The synchronous path neither copies the token nor suspends; only an async validator
            // pays for either. A validator that throws has failed to decide, which is the server's
            // failure rather than the client's: answered 500, not with a challenge that would send
            // the client into re-authorization.
            std::optional<TokenValidation> validation;
            bool validator_failed = false;
            try {
                if (token.empty()) {
                    validation = TokenValidation(false);
                } else if (async_bearer_token_validator_) {
                    // The request buffer that `token` views may not outlive the validator's
                    // suspension.
                    const auto owned_token = std::make_shared<const std::string>(token);
                    validation = co_await async_bearer_token_validator_(*owned_token);
                } else {
                    validation = bearer_token_validator_(token);
                }
            } catch (...) {
                validator_failed = true;
            }
            if (validator_failed) {
                co_return detail_session_mgr::make_error_response(
                    request, http::status::internal_server_error, "Bearer token validation failed");
            }
            if (!validation->accepted) {
                auto response = detail_session_mgr::make_error_response(
                    request, http::status::unauthorized, "Invalid bearer token");
                response.set(http::field::www_authenticate, www_authenticate_value_);
                co_return response;
            }
            principal_id = std::move(validation->principal_id);
            token_scopes = std::move(validation->scopes);
        }

        co_return std::nullopt;
    }

    Task<Reply> handle_request(const detail::IncomingRequest& request,
                               boost::asio::any_io_executor conn_strand,
                               std::unique_ptr<Server>& stateless_server, detail::BudgetLease& bytes,
                               std::optional<std::string> principal_id,
                               const std::optional<std::vector<std::string>>& token_scopes) {
        if (closed.load(std::memory_order_acquire)) {
            co_return detail_session_mgr::make_error_response(
                request, http::status::service_unavailable, "Transport closed");
        }

        if (auto document = serve_protected_resource_metadata(request)) {
            co_return std::move(*document);
        }

        if (custom_handler) {
            auto custom_response = custom_handler(detail::to_string_request(request));
            if (custom_response.has_value()) {
                co_return std::move(*custom_response);
            }
        }

        if (is_unauthenticated_path(request)) {
            // An exempt path is excluded from MCP dispatch, not merely excused from the bearer
            // check. Serving MCP here would answer it with no authentication at all, so once the
            // metadata route and the custom handler have both declined, nothing is left to answer
            // it.
            co_return detail_session_mgr::make_error_response(request, http::status::not_found,
                                                              "Not found");
        }

        if (legacy_sse_) {
            const auto path = http_request_path(detail::to_std_string_view(request.target()));
            if (path == legacy_sse_->options().sse_path) {
                co_return handle_legacy_sse_get(
                    request, detail::request_principal(principal_id, request_authorization(request)),
                    conn_strand);
            }
            if (path == legacy_sse_->options().message_path) {
                co_return handle_legacy_sse_post(
                    request, detail::request_principal(principal_id, request_authorization(request)),
                    bytes, token_scopes);
            }
        }

        if (request.method() == http::verb::post) {
            co_return co_await handle_post(request, conn_strand, stateless_server, bytes,
                                           std::move(principal_id), token_scopes);
        }

        // A 2026-07-28 client has no session to read from or end, so GET and DELETE are not part
        // of its protocol. A request naming a session is a legacy client's, unless no legacy
        // client is served, and then no session can exist.
        const bool serves_legacy = !protocol_policy_ || protocol_policy_->serve_legacy;
        if (const auto version = detail::http_header(request, "MCP-Protocol-Version");
            !serves_legacy || (version && !is_legacy_protocol_version(*version) &&
                               request.find("Mcp-Session-Id") == request.end())) {
            auto response = detail_session_mgr::make_error_response(
                request, http::status::method_not_allowed, "Method not allowed");
            response.set(http::field::allow, "POST");
            co_return response;
        }

        if (stateless_json_mode_) {
            auto response = detail_session_mgr::make_error_response(
                request, http::status::method_not_allowed, "Method not allowed");
            response.set(http::field::allow, "POST");
            co_return response;
        }

        if (request.method() == http::verb::get) {
            co_return co_await handle_get(
                request, detail::request_principal(principal_id, request_authorization(request)), bytes,
                conn_strand);
        }

        if (request.method() == http::verb::delete_) {
            co_return co_await handle_delete(
                request, detail::request_principal(principal_id, request_authorization(request)));
        }

        auto response = detail_session_mgr::make_error_response(
            request, http::status::method_not_allowed, "Method not allowed");
        response.set(http::field::allow, "GET, POST, DELETE");
        co_return response;
    }

    StringResponse initialize_not_served_response(const detail::IncomingRequest& request,
                                                  const nlohmann::json& request_json) const {
        auto served = served_protocol_versions(protocol_policy_.value_or(ServerProtocolPolicy{}));
        const auto id = request_json.value("id", nlohmann::json(nullptr));
        nlohmann::json error_body = {
            {"jsonrpc", "2.0"},
            {
                "error",
                {
                    {"code", mcp::constants::jsonrpc::g_METHOD_NOT_FOUND},
                    {"message", detail::initialize_not_served_message(served)},
                    {"data", {{"supported", std::move(served)}}},
                },
            },
        };
        if (detail::is_request_id(id)) {
            error_body["id"] = id;
        }
        return detail_session_mgr::make_json_response(request, http::status::not_found,
                                                      mcp::detail::dump_json(error_body));
    }

    /// Opens a session for a GET of the event stream's path; the stream answers the GET.
    Reply handle_legacy_sse_get(const detail::IncomingRequest& request, std::string principal,
                                const boost::asio::any_io_executor& conn_strand) {
        if (request.method() != http::verb::get) {
            auto response = detail_session_mgr::make_error_response(
                request, http::status::method_not_allowed, "Method not allowed");
            response.set(http::field::allow, "GET");
            return response;
        }
        if (protocol_policy_ && !protocol_policy_->serve_legacy) {
            return detail_session_mgr::make_error_response(request, http::status::not_found,
                                                           "Not found");
        }
        if (closed.load(std::memory_order_acquire)) {
            return detail_session_mgr::make_error_response(request, http::status::service_unavailable,
                                                           "Transport closed");
        }
        const auto loop = loop_of_connection(conn_strand);
        auto server = build_server(loop);
        if (!server) {
            return detail_session_mgr::make_error_response(request, http::status::service_unavailable,
                                                           "Server unavailable");
        }
        std::size_t max_sessions = 0;
        detail::LegacySseSessions::Limits limits;
        {
            std::scoped_lock lock(configuration_mutex_);
            max_sessions = session_limits.max_sessions;
        }
        limits.max_bytes = stream_options_.max_queued_bytes;
        limits.max_messages = stream_options_.max_queued_notifications;
        limits.counters = stream_counters_;
        const auto deprecations = server->deprecation_reporter();
        std::shared_ptr<detail::LegacySseSession> session;
        {
            // Under the lock Streamable HTTP sessions are added under, so the two kinds share
            // SessionLimits::max_sessions.
            std::unique_lock lock(sessions_mutex_);
            limits.max_sessions = max_sessions > sessions.size() ? max_sessions - sessions.size() : 0;
            session =
                legacy_sse_->open(loop, conn_strand, std::move(principal), limits, std::move(server));
        }
        if (!session) {
            return detail_session_mgr::make_error_response(
                request, http::status::service_unavailable,
                closed.load(std::memory_order_acquire) ? "Transport closed" : "Too many sessions");
        }
        deprecations->report(DeprecatedFeature::eHttpSse);
        return session;
    }

    Reply handle_legacy_sse_post(const detail::IncomingRequest& request, const std::string& principal,
                                 detail::BudgetLease& bytes,
                                 const std::optional<std::vector<std::string>>& token_scopes) const {
        if (request.method() != http::verb::post) {
            auto response = detail_session_mgr::make_error_response(
                request, http::status::method_not_allowed, "Method not allowed");
            response.set(http::field::allow, "POST");
            return response;
        }
        if (closed.load(std::memory_order_acquire)) {
            return detail_session_mgr::make_error_response(request, http::status::service_unavailable,
                                                           "Transport closed");
        }
        const auto session_id =
            detail::LegacySseSessions::session_id_of(detail::to_std_string_view(request.target()));
        if (!session_id) {
            return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                           "sessionId is required");
        }
        // The same answer for an unknown id and another principal's, so ids cannot be probed.
        const auto session = legacy_sse_->find(*session_id);
        if (!session || ((bearer_token_validator_ || async_bearer_token_validator_) &&
                         session->principal != principal)) {
            return detail_session_mgr::make_error_response(request, http::status::not_found,
                                                           "Session not found");
        }

        auto request_json = detail::parse_peer_json(request.body());
        if (request_json.is_discarded() || !request_json.is_object()) {
            return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                           "Invalid JSON-RPC payload");
        }
        if (!bytes.grow_to(request.body().size() + detail::json_memory_cost(request_json))) {
            return detail_session_mgr::make_error_response(request, http::status::service_unavailable,
                                                           "Server busy");
        }
        if (auto refusal = check_request_scopes(request, request_json, token_scopes)) {
            return std::move(*refusal);
        }
        // initialize is a request of the earlier revisions whatever version it asks for.
        if (detail::is_modern_http_request(request_json,
                                           detail::http_header(request, "MCP-Protocol-Version"))) {
            return detail_session_mgr::make_jsonrpc_error_response(
                request, http::status::bad_request,
                mcp::constants::jsonrpc::g_UNSUPPORTED_PROTOCOL_VERSION,
                "The HTTP+SSE transport serves only protocol revisions before 2026-07-28");
        }
        if (request_json.contains("id") && request_json.contains("method") &&
            !detail::is_request_id(request_json.at("id"))) {
            return detail_session_mgr::make_jsonrpc_error_response(
                request, http::status::bad_request, mcp::constants::jsonrpc::g_INVALID_REQUEST,
                "JSON-RPC request id must be a string or an integer within int64_t");
        }
        // A request is refused while the session's writes wait for its stream, since its answer
        // would wait in memory too. Responses and notifications still go through: they make the
        // server write nothing.
        if (request_json.contains("method") && request_json.contains("id") && session->behind()) {
            return detail_session_mgr::make_error_response(request, http::status::service_unavailable,
                                                           "Server busy");
        }
        std::optional<std::string> request_key;
        if (request_json.contains("method") && request_json.contains("id")) {
            request_key = mcp::detail::dump_json(request_json.at("id"));
            session->request_started(*request_key);
        } else if (detail_session_mgr::is_cancellation(request_json)) {
            session->request_cancelled(
                mcp::detail::dump_json(request_json.at("params").at("requestId")));
        }
        try {
            session->pipe->deliver(std::move(request_json));
        } catch (const TransportError&) {
            if (request_key) {
                session->request_cancelled(*request_key);
            }
            return detail_session_mgr::make_error_response(request, http::status::not_found,
                                                           "Session not found");
        }
        return detail_session_mgr::make_empty_json_response(request, http::status::accepted);
    }

    static bool has_valid_protocol_header(const detail::IncomingRequest& request) {
        const auto protocol_header_it = request.find("MCP-Protocol-Version");
        return protocol_header_it == request.end() ||
               is_legacy_protocol_version(
                   detail_session_mgr::protocol_header_value(protocol_header_it));
    }

    /// Dispatching on another executor is spelled as a named coroutine rather than a lambda handed
    /// to co_spawn. A closure is built in the caller's frame and carries its captures there, and on
    /// GCC 11 an object that lives in a coroutine frame across a suspension can be corrupted -- see
    /// the SSO note in docs/contributing.rst. Taking the arguments by value moves them into this
    /// coroutine's own frame instead, leaving nothing of the request in the caller's.
    static Task<std::string> dispatch_on_executor(Server* server, nlohmann::json request_json,
                                                  std::string principal) {
        RequestContext request_context;
        request_context.principal = std::move(principal);
        co_return co_await server->dispatch_request_direct(std::move(request_json),
                                                           std::move(request_context));
    }

    Task<StringResponse> handle_stateless_post(const detail::IncomingRequest& request,
                                               nlohmann::json request_json,
                                               std::unique_ptr<Server>& stateless_server,
                                               std::string principal,
                                               boost::asio::any_io_executor dispatch_executor) const {
        if (closed.load(std::memory_order_acquire)) {
            co_return detail_session_mgr::make_error_response(
                request, http::status::service_unavailable, "Transport closed");
        }

        const bool is_initialize = detail_session_mgr::is_initialize_request(request_json);
        if (!is_initialize && !has_valid_protocol_header(request)) {
            co_return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                              "Invalid MCP-Protocol-Version header");
        }

        if (!request_json.contains("id") || !request_json.contains("method")) {
            co_return detail_session_mgr::make_empty_json_response(request, http::status::accepted);
        }

        if (!stateless_server) {
            stateless_server = build_server(dispatch_executor);
        }

        auto response_body = co_await boost::asio::co_spawn(
            dispatch_executor,
            dispatch_on_executor(stateless_server.get(), std::move(request_json), std::move(principal)),
            boost::asio::use_awaitable);
        co_return detail_session_mgr::make_json_response(request, http::status::ok,
                                                         std::move(response_body));
    }

    /// Serves a 2026-07-28 request, which carries everything it needs and belongs to no session:
    /// its mirrored headers are checked, it is dispatched to the shared modern server, and its
    /// JSON-RPC errors are answered with the HTTP status the specification gives them. No session is
    /// created or looked up, and Mcp-Session-Id is neither read nor sent.
    ///
    /// @p check_headers is false for a request that names no 2026-07-28 version and reaches here
    /// only because legacy clients are not served; the server refuses it.
    Task<Reply> handle_modern_post(const detail::IncomingRequest& request, nlohmann::json request_json,
                                   bool check_headers, boost::asio::any_io_executor conn_strand,
                                   std::string principal, detail::BudgetLease& bytes) {
        if (closed.load(std::memory_order_acquire)) {
            co_return detail_session_mgr::make_error_response(
                request, http::status::service_unavailable, "Transport closed");
        }

        // 2026-07-28 defines no notification a client sends over HTTP, so one is accepted and
        // dropped.
        if (!request_json.contains("id")) {
            co_return detail_session_mgr::make_empty_json_response(request, http::status::accepted);
        }
        if (!detail::is_request_id(request_json.at("id"))) {
            co_return detail_session_mgr::make_jsonrpc_error_response(
                request, http::status::bad_request, mcp::constants::jsonrpc::g_INVALID_REQUEST,
                "JSON-RPC request id must be a string or an integer within int64_t");
        }

        if (check_headers) {
            if (auto mismatch = detail::modern_header_mismatch(request, request_json)) {
                header_mismatch_rejections_.fetch_add(1, std::memory_order_relaxed);
                co_return detail_session_mgr::make_jsonrpc_error_response(
                    request, http::status::bad_request, mcp::constants::jsonrpc::g_HEADER_MISMATCH,
                    "Header mismatch: " + *mismatch, request_json.at("id"));
            }
            if (auto refusal = detail::missing_modern_version(request_json)) {
                co_return detail_session_mgr::make_jsonrpc_error_response(
                    request, http::status::bad_request, mcp::constants::jsonrpc::g_INVALID_PARAMS,
                    std::move(*refusal), request_json.at("id"));
            }
        }

        const detail::ModernStart start{
            .strand = conn_strand,
            .dispatch_executor = loop_of_connection(conn_strand),
            .options = stream_options_,
            .counters = stream_counters_,
            .json_only = json_only_mode_->load(std::memory_order_acquire),
            .budget = &bytes.counter(),
            .budget_limit = bytes.limit(),
            .check_headers = check_headers,
        };
        auto server = modern_server();
        auto dispatch = [&server](nlohmann::json json, RequestContext context) {
            return dispatch_modern(server, std::move(json), std::move(context));
        };
        auto exchange = detail::start_modern_exchange(request, std::move(request_json),
                                                      std::move(principal), start, dispatch);
        co_return exchange;
    }

    /// Takes the server by value, so it outlives a connection that ends before the answer does.
    static Task<std::string> dispatch_modern(std::shared_ptr<Server> server,
                                             nlohmann::json request_json,
                                             RequestContext request_context) {
        co_return co_await server->dispatch_request_direct(std::move(request_json),
                                                           std::move(request_context));
    }

    static Task<bool> write_chunk(Connection& stream, const std::string& text) {
        boost::system::error_code error;
        co_await boost::asio::async_write(
            stream, http::make_chunk(boost::asio::buffer(text)),
            boost::asio::redirect_error(boost::asio::use_awaitable, error));
        co_return !error;
    }

    /// Leaves the stream of @p legacy without a connection, unless a resume took it over: its
    /// events then wait in the event store.
    static void detach_stream(const detail_session_mgr::LegacyStream& legacy) {
        auto& session = *legacy.session;
        std::scoped_lock lock(session.response_mutex);
        if (legacy.request_key.empty()) {
            if (session.get_generation == legacy.generation) {
                session.get_timer.reset();
                session.get_events.clear();
            }
            return;
        }
        const auto pending = session.pending_responses.find(legacy.request_key);
        if (pending != session.pending_responses.end() &&
            pending->second.generation == legacy.generation) {
            pending->second.detached = true;
            pending->second.stream_events.clear();
        }
    }

    /// Writes a stream of a session of 2025-11-25 or earlier as its events come: the events of a
    /// POST and finally its response, or the GET stream until the session ends. A POST answered
    /// before anything else was sent gets one complete response, as when nothing streams. A
    /// client that goes away cancels nothing, since the specification does not make a disconnect
    /// a cancellation: the stream's events wait in the event store, where a GET with
    /// Last-Event-ID resumes it.
    ///
    /// @return Whether the connection may carry another request.
    Task<bool> serve_legacy_stream(Connection& stream, const detail::IncomingRequest& request,
                                   std::shared_ptr<detail_session_mgr::LegacyStream> legacy,
                                   detail::BudgetLease& bytes, detail::BudgetLease& slot) const {
        auto& session = *legacy->session;
        const bool get_stream = legacy->request_key.empty();
        SseEventList events = std::move(legacy->replay);
        bool stream_open = false;
        // What the head of the stream told the client, once it is written.
        bool stream_keeps_alive = false;
        for (;;) {
            bool finished = false;
            bool replaced = false;
            bool wrote = false;
            std::optional<std::string> response_body;
            {
                std::scoped_lock lock(session.response_mutex);
                SseEventList* waiting = nullptr;
                if (get_stream) {
                    replaced = session.get_generation != legacy->generation;
                    if (!replaced) {
                        waiting = &session.get_events;
                        finished = session.ended || draining_.load(std::memory_order_acquire);
                        if (finished) {
                            session.get_timer.reset();
                        }
                    }
                } else {
                    const auto pending = session.pending_responses.find(legacy->request_key);
                    if (pending == session.pending_responses.end()) {
                        finished = true;
                    } else if (pending->second.generation != legacy->generation) {
                        replaced = true;
                    } else {
                        waiting = &pending->second.stream_events;
                        if (pending->second.response_ready) {
                            finished = true;
                            response_body = std::move(pending->second.response_body);
                        }
                    }
                }
                if (waiting != nullptr) {
                    for (auto& event : *waiting) {
                        events.push_back(std::move(event));
                    }
                    waiting->clear();
                }
                if (finished && !get_stream && !replaced) {
                    session.pending_responses.erase(legacy->request_key);
                }
            }
            if (replaced || closed.load(std::memory_order_acquire)) {
                // A resume serves the stream now, or the transport is closing.
                co_return false;
            }

            if (!events.empty() && !legacy->priming.empty()) {
                events.insert(events.begin(), std::make_move_iterator(legacy->priming.begin()),
                              std::make_move_iterator(legacy->priming.end()));
                legacy->priming.clear();
            }

            if (finished && !stream_open && !get_stream) {
                StringResponse response;
                if (!response_body.has_value()) {
                    response = detail_session_mgr::make_error_response(
                        request, http::status::internal_server_error,
                        "Missing response body for request");
                } else if (!events.empty()) {
                    response = detail_session_mgr::make_sse_response(request, events, legacy->retry);
                } else {
                    response = detail_session_mgr::make_json_response(request, http::status::ok,
                                                                      std::move(*response_body));
                }
                response.set("Mcp-Session-Id", session.session_id);
                if (draining_.load(std::memory_order_acquire)) {
                    response.keep_alive(false);
                }
                boost::system::error_code error;
                co_await http::async_write(
                    stream, response, boost::asio::redirect_error(boost::asio::use_awaitable, error));
                co_return !error && response.keep_alive();
            }

            if (!stream_open && (legacy->open_at_once || !events.empty())) {
                http::response<http::empty_body> header{http::status::ok, request.version()};
                header.set(http::field::server, "mcp-cpp-sdk");
                header.set(http::field::content_type, "text/event-stream");
                header.set(http::field::cache_control, "no-cache");
                header.set("X-Accel-Buffering", "no");
                header.set("Mcp-Session-Id", session.session_id);
                stream_keeps_alive = request.keep_alive() && !draining_.load(std::memory_order_acquire);
                header.keep_alive(stream_keeps_alive);
                header.chunked(true);
                http::response_serializer<http::empty_body> serializer{header};
                boost::system::error_code error;
                co_await http::async_write_header(
                    stream, serializer, boost::asio::redirect_error(boost::asio::use_awaitable, error));
                if (error) {
                    detach_stream(*legacy);
                    co_return false;
                }
                stream_open = true;
                wrote = true;
                if (get_stream) {
                    // An open GET stream holds no HttpConnectionLimits::max_requests slot.
                    slot.release();
                }
            }

            if (!events.empty()) {
                std::string text;
                for (const auto& [id, data] : events) {
                    detail::append_sse_event(text, id, data,
                                             std::exchange(legacy->retry, std::nullopt));
                }
                events.clear();
                const bool written = co_await write_chunk(stream, text);
                bytes.give_back(std::exchange(legacy->replay_charge, 0));
                if (!written) {
                    detach_stream(*legacy);
                    co_return false;
                }
                wrote = true;
            }

            if (finished) {
                boost::system::error_code error;
                co_await boost::asio::async_write(
                    stream, http::make_chunk_last(),
                    boost::asio::redirect_error(boost::asio::use_awaitable, error));
                co_return !error && stream_keeps_alive;
            }

            // A signal that comes while a write is suspended finds no wait to cancel, so after a
            // write the stream looks for events again before it waits.
            if (wrote) {
                continue;
            }

            // An open stream carries a comment now and then, which keeps intermediaries from
            // closing it and finds a client that left.
            if (stream_open) {
                legacy->signal->expires_after(stream_options_.keepalive_interval);
            } else {
                legacy->signal->expires_at(std::chrono::steady_clock::time_point::max());
            }
            boost::system::error_code wait_error;
            co_await legacy->signal->async_wait(
                boost::asio::redirect_error(boost::asio::use_awaitable, wait_error));
            if (!wait_error && stream_open && !co_await write_chunk(stream, ": keep-alive\n\n")) {
                detach_stream(*legacy);
                co_return false;
            }
        }
    }

    std::variant<std::shared_ptr<detail_session_mgr::SessionRuntime>, StringResponse>
    resolve_session_for_post(const detail::IncomingRequest& request, const nlohmann::json& request_json,
                             std::string principal, const boost::asio::any_io_executor& loop) {
        if (closed.load(std::memory_order_acquire)) {
            return detail_session_mgr::make_error_response(request, http::status::service_unavailable,
                                                           "Transport closed");
        }

        const auto session_header_it = request.find("Mcp-Session-Id");
        if (session_header_it == request.end()) {
            if (!detail_session_mgr::is_initialize_request(request_json)) {
                return detail_session_mgr::make_jsonrpc_error_response(
                    request, http::status::bad_request, mcp::constants::jsonrpc::g_INVALID_REQUEST,
                    "Missing Mcp-Session-Id header; only initialize is allowed without a session");
            }
            if (at_session_limit()) {
                return detail_session_mgr::make_error_response(
                    request, http::status::service_unavailable, "Too many sessions");
            }
            auto created = create_session(std::move(principal), loop);
            if (created == nullptr && !closed.load(std::memory_order_acquire)) {
                return detail_session_mgr::make_error_response(
                    request, http::status::service_unavailable, "Too many sessions");
            }
            return created;
        }

        std::string session_id_value(session_header_it->value());
        auto session = find_session(session_id_value);
        if (session == nullptr || !session_belongs_to(*session, principal)) {
            return detail_session_mgr::make_jsonrpc_error_response(
                request, http::status::not_found, mcp::constants::jsonrpc::g_INVALID_REQUEST,
                "Session not found");
        }
        return session;
    }

    Task<StringResponse> wait_for_response(
        detail_session_mgr::SessionRuntime* session, const detail::IncomingRequest& request,
        const std::string& request_id_key,
        std::shared_ptr<boost::asio::steady_timer> timer_signal) const {
        for (;;) {
            if (closed.load(std::memory_order_acquire)) {
                consume_pending_response(session, request_id_key);
                co_return detail_session_mgr::make_error_response(
                    request, http::status::internal_server_error,
                    "Transport closed while waiting response");
            }

            bool response_ready = false;
            {
                std::scoped_lock lock(session->response_mutex);
                auto pending_it = session->pending_responses.find(request_id_key);
                if (pending_it == session->pending_responses.end()) {
                    co_return detail_session_mgr::make_error_response(
                        request, http::status::internal_server_error, "Response lost");
                }
                response_ready = pending_it->second.response_ready;
            }
            if (response_ready) {
                break;
            }

            // Cancelling the timer is how a response is signalled, so cancellation is the expected
            // end of every wait. It is taken as an error code rather than thrown and caught on every
            // request.
            boost::system::error_code wait_error;
            co_await timer_signal->async_wait(
                boost::asio::redirect_error(boost::asio::use_awaitable, wait_error));
            if (wait_error && wait_error != boost::asio::error::operation_aborted) {
                throw boost::system::system_error(wait_error);
            }
        }

        auto result = consume_pending_response(session, request_id_key);
        if (!result.response_body.has_value()) {
            co_return detail_session_mgr::make_error_response(
                request, http::status::internal_server_error, "Missing response body for request");
        }

        const auto accept_it = request.find(http::field::accept);
        const bool client_accepts_sse =
            accept_it != request.end() &&
            detail::to_std_string_view(accept_it->value()).find("text/event-stream") !=
                std::string_view::npos;

        if (!json_only_mode_->load(std::memory_order_acquire) && client_accepts_sse &&
            !result.stream_events.empty()) {
            auto response = detail_session_mgr::make_sse_response(request, result.stream_events);
            response.set("Mcp-Session-Id", session->session_id);
            co_return response;
        }

        auto response = detail_session_mgr::make_json_response(request, http::status::ok,
                                                               std::move(*result.response_body));
        response.set("Mcp-Session-Id", session->session_id);
        co_return response;
    }

    /// @p principal_id is the principal the bearer token validator named, if it named one. Requests
    /// are attributed to it, or else to a digest of their Authorization header. A request served
    /// without a session carries that principal; a session belongs to the principal that created it.
    Task<Reply> handle_post(const detail::IncomingRequest& request,
                            boost::asio::any_io_executor conn_strand,
                            std::unique_ptr<Server>& stateless_server, detail::BudgetLease& bytes,
                            std::optional<std::string> principal_id,
                            const std::optional<std::vector<std::string>>& token_scopes) {
        if (closed.load(std::memory_order_acquire)) {
            co_return detail_session_mgr::make_error_response(
                request, http::status::service_unavailable, "Transport closed");
        }

        auto request_json = detail::parse_peer_json(request.body());
        if (request_json.is_discarded() || !request_json.is_object()) {
            co_return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                              "Invalid JSON-RPC payload");
        }
        // Held until the answer is written: the parsed message can be far larger than its body.
        if (!bytes.grow_to(request.body().size() + detail::json_memory_cost(request_json))) {
            co_return detail_session_mgr::make_error_response(
                request, http::status::service_unavailable, "Server busy");
        }
        // Before the request is dispatched or any stream for its answer is opened.
        if (auto refusal = check_request_scopes(request, request_json, token_scopes)) {
            co_return std::move(*refusal);
        }

        const auto protocol_header_it = request.find("MCP-Protocol-Version");
        if (detail::is_modern_http_request(request_json,
                                           detail::http_header(request, "MCP-Protocol-Version"))) {
            co_return co_await handle_modern_post(
                request, std::move(request_json), true, conn_strand,
                detail::request_principal(principal_id, request_authorization(request)), bytes);
        }
        if (protocol_policy_ && !protocol_policy_->serve_legacy) {
            co_return co_await handle_modern_post(
                request, std::move(request_json), false, conn_strand,
                detail::request_principal(principal_id, request_authorization(request)), bytes);
        }

        const bool is_initialize = detail_session_mgr::is_initialize_request(request_json);
        if (is_initialize && protocol_header_it != request.end()) {
            const auto version = detail_session_mgr::protocol_header_value(protocol_header_it);
            if (is_modern_protocol_version(version)) {
                // initialize does not exist in 2026-07-28; the error names the versions served.
                co_return initialize_not_served_response(request, request_json);
            }
            if (!is_legacy_protocol_version(version)) {
                co_return detail_session_mgr::make_error_response(
                    request, http::status::bad_request, "Invalid MCP-Protocol-Version header");
            }
        }

        if (stateless_json_mode_) {
            co_return co_await handle_stateless_post(
                request, std::move(request_json), stateless_server,
                detail::request_principal(principal_id, request_authorization(request)),
                loop_of_connection(conn_strand));
        }

        // The Server answers a request whose id is neither a string nor an integer within int64_t
        // without an id, since it has none it may echo, so that answer could never be matched to
        // this request.
        if (request_json.contains("id") && request_json.contains("method") &&
            !detail::is_request_id(request_json.at("id"))) {
            co_return detail_session_mgr::make_jsonrpc_error_response(
                request, http::status::bad_request, mcp::constants::jsonrpc::g_INVALID_REQUEST,
                "JSON-RPC request id must be a string or an integer within int64_t");
        }

        auto session_var = resolve_session_for_post(
            request, request_json,
            detail::request_principal(principal_id, request_authorization(request)),
            loop_of_connection(conn_strand));
        if (std::holds_alternative<StringResponse>(session_var)) {
            co_return std::get<StringResponse>(session_var);
        }
        auto session = std::get<std::shared_ptr<detail_session_mgr::SessionRuntime>>(session_var);
        if (session == nullptr || session->pipe == nullptr) {
            co_return detail_session_mgr::make_error_response(
                request, http::status::service_unavailable, "Transport closed");
        }

        if (!is_initialize) {
            if (protocol_header_it != request.end() &&
                !detail_session_mgr::session_accepts_version(
                    detail_session_mgr::protocol_header_value(protocol_header_it),
                    session->protocol_version())) {
                co_return detail_session_mgr::make_error_response(
                    request, http::status::bad_request, "Invalid MCP-Protocol-Version header");
            }
        } else if (request.find("Mcp-Session-Id") == request.end()) {
            // Only the initialize that creates a session negotiates its version. The Server refuses
            // an initialize on a session that already has one, and that refusal must not change
            // the version the client and the session agreed on.
            const auto requested_protocol_version =
                detail_session_mgr::initialize_protocol_version(request_json)
                    .value_or(std::string(mcp::constants::protocol::g_LATEST_LEGACY_PROTOCOL_VERSION));
            session->set_protocol_version(
                protocol_policy_
                    ? negotiate_protocol_version(requested_protocol_version, *protocol_policy_)
                    : std::string(negotiate_protocol_version(requested_protocol_version)));
        }

        // A session exists to serve the client that initialized it, so one whose initialize did
        // not succeed is not kept.
        const bool created_here = is_initialize && request.find("Mcp-Session-Id") == request.end();
        if (!request_json.contains("id") || !request_json.contains("method")) {
            if (created_here) {
                destroy_session(session->session_id);
                co_return detail_session_mgr::make_jsonrpc_error_response(
                    request, http::status::bad_request, mcp::constants::jsonrpc::g_INVALID_REQUEST,
                    "initialize must be a request");
            }
            session->pipe->deliver(std::move(request_json));
            auto response =
                detail_session_mgr::make_empty_json_response(request, http::status::accepted);
            response.set("Mcp-Session-Id", session->session_id);
            co_return response;
        }

        const auto request_id_key = mcp::detail::dump_json(request_json.at("id"));

        auto timer_signal = std::make_shared<boost::asio::steady_timer>(conn_strand);
        timer_signal->expires_at(std::chrono::steady_clock::time_point::max());

        // A client that takes SSE over HTTP/1.1 gets the request's events as they come, so a
        // request of the server's own reaches it while the handler waits for the answer.
        const auto accept_it = request.find(http::field::accept);
        const bool streams =
            !is_initialize && request.version() >= mcp::detail::constants::http_client::g_VERSION_11 &&
            !json_only_mode_->load(std::memory_order_acquire) && accept_it != request.end() &&
            detail::to_std_string_view(accept_it->value()).find("text/event-stream") !=
                std::string_view::npos;
        // The priming event is stored before the request reaches the server, so that it comes
        // before every event of the stream and a resume from it misses none.
        const bool primes = streams && legacy_stream_options_.prime_post_streams &&
                            session->protocol_version() >= "2025-11-25";
        SseEventList priming;
        {
            std::scoped_lock lock(session->response_mutex);
            if (session->pending_responses.contains(request_id_key)) {
                co_return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                                  "Request id already pending");
            }
            auto stream_id = std::to_string(++session->streams);
            if (primes) {
                auto event_id = session->event_store.append(std::string(), stream_id);
                priming.emplace_back(std::move(event_id), std::string());
            }
            session->pending_responses.emplace(request_id_key, detail_session_mgr::PendingResponse{
                                                                   .ready_timer = timer_signal,
                                                                   .response_body = std::nullopt,
                                                                   .stream_events = {},
                                                                   .response_ready = false,
                                                                   .stream = std::move(stream_id),
                                                               });
        }

        session->pipe->deliver(std::move(request_json));

        if (streams) {
            auto legacy = std::make_shared<detail_session_mgr::LegacyStream>();
            legacy->session = std::move(session);
            legacy->request_key = request_id_key;
            legacy->signal = std::move(timer_signal);
            legacy->priming = std::move(priming);
            if (primes) {
                legacy->retry = legacy_stream_options_.sse_retry;
            }
            co_return legacy;
        }

        auto response =
            co_await wait_for_response(session.get(), request, request_id_key, timer_signal);
        if (created_here && !session->established.load(std::memory_order_acquire)) {
            destroy_session(session->session_id);
        }
        co_return response;
    }

    Task<StringResponse> handle_delete(const detail::IncomingRequest& request, std::string principal) {
        const auto session_header_it = request.find("Mcp-Session-Id");
        if (session_header_it == request.end()) {
            co_return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                              "Missing Mcp-Session-Id header");
        }

        std::string session_id_value(session_header_it->value());
        auto session = find_session(session_id_value);
        if (session == nullptr || !session_belongs_to(*session, principal)) {
            co_return detail_session_mgr::make_jsonrpc_error_response(
                request, http::status::not_found, mcp::constants::jsonrpc::g_INVALID_REQUEST,
                "Session not found");
        }

        const auto protocol_header_it = request.find("MCP-Protocol-Version");
        if (protocol_header_it != request.end() &&
            !detail_session_mgr::session_accepts_version(
                detail_session_mgr::protocol_header_value(protocol_header_it),
                session->protocol_version())) {
            co_return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                              "Invalid MCP-Protocol-Version header");
        }

        destroy_session(session_id_value);
        co_return detail_session_mgr::make_json_response(request, http::status::ok, "{}");
    }

    /// A GET opens the session's stream for messages that belong to no request, or with
    /// Last-Event-ID resumes a stream: one still going on is served live from there, and one that
    /// ended is replayed.
    Task<Reply> handle_get(const detail::IncomingRequest& request, std::string principal,
                           detail::BudgetLease& bytes, boost::asio::any_io_executor conn_strand) {
        const auto session_header_it = request.find("Mcp-Session-Id");
        if (session_header_it == request.end()) {
            co_return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                              "Missing Mcp-Session-Id header");
        }

        std::string session_id_value(session_header_it->value());
        auto session = find_session(session_id_value);
        if (session == nullptr || !session_belongs_to(*session, principal)) {
            co_return detail_session_mgr::make_jsonrpc_error_response(
                request, http::status::not_found, mcp::constants::jsonrpc::g_INVALID_REQUEST,
                "Session not found");
        }

        const auto protocol_header_it = request.find("MCP-Protocol-Version");
        if (protocol_header_it != request.end() &&
            !detail_session_mgr::session_accepts_version(
                detail_session_mgr::protocol_header_value(protocol_header_it),
                session->protocol_version())) {
            co_return detail_session_mgr::make_error_response(request, http::status::bad_request,
                                                              "Invalid MCP-Protocol-Version header");
        }
        if (!detail::get_accepts_event_stream(request)) {
            co_return detail_session_mgr::make_error_response(
                request, http::status::not_acceptable,
                "Not Acceptable: the client must accept text/event-stream");
        }

        auto signal = std::make_shared<boost::asio::steady_timer>(conn_strand);
        signal->expires_at(std::chrono::steady_clock::time_point::max());
        auto legacy = std::make_shared<detail_session_mgr::LegacyStream>();
        legacy->signal = signal;
        legacy->open_at_once = true;

        const auto last_event_id_it = request.find("Last-Event-ID");
        if (last_event_id_it != request.end()) {
            auto last_id = std::string(last_event_id_it->value());
            std::optional<SseEventList> missed_events;
            bool live = false;
            // The connection that served the stream until now, woken to see it was replaced.
            std::shared_ptr<boost::asio::steady_timer> replaced;
            {
                std::scoped_lock lock(session->response_mutex);
                missed_events = session->event_store.events_after(last_id);
                const auto stream_name = session->event_store.stream_of(last_id);
                if (missed_events.has_value() && stream_name.has_value()) {
                    // A stream still going on is taken over from the connection that served it,
                    // which may not have noticed yet that its client left.
                    if (*stream_name == session->get_stream && !session->ended) {
                        live = true;
                        legacy->generation = ++session->get_generation;
                        replaced = std::move(session->get_timer);
                        session->get_timer = signal;
                        session->get_events.clear();
                    } else {
                        for (auto& [key, pending] : session->pending_responses) {
                            if (pending.stream != *stream_name || pending.response_ready) {
                                continue;
                            }
                            live = true;
                            legacy->request_key = key;
                            legacy->generation = ++pending.generation;
                            pending.detached = false;
                            replaced = std::move(pending.ready_timer);
                            pending.ready_timer = signal;
                            pending.stream_events.clear();
                            break;
                        }
                    }
                }
            }
            if (replaced) {
                signal_timer(replaced);
            }
            if (!missed_events.has_value()) {
                co_return detail_session_mgr::make_error_response(
                    request, http::status::gone, "Event ID has been evicted from store");
            }
            // Each replay holds its own copy of the events until the client has read it, so the
            // copies count against what requests may hold.
            std::size_t replay_bytes = 0;
            for (const auto& [id, data] : *missed_events) {
                replay_bytes += 2 * (id.size() + data.size());
            }
            if (!bytes.grow_to(replay_bytes)) {
                if (live) {
                    // detach_stream() reaches the session through the stream.
                    legacy->session = std::move(session);
                    detach_stream(*legacy);
                }
                co_return detail_session_mgr::make_error_response(
                    request, http::status::service_unavailable, "Server busy");
            }
            if (!live) {
                // An empty stream is an answer here too: the client asked to resume one.
                co_return detail_session_mgr::make_sse_response(request, *missed_events);
            }
            legacy->session = std::move(session);
            legacy->replay = std::move(*missed_events);
            co_return legacy;
        }

        const bool primes = session->protocol_version() >= "2025-11-25";
        {
            std::scoped_lock lock(session->response_mutex);
            if (session->get_timer != nullptr) {
                // Each message goes on one stream, so a session has one GET stream at a time.
                co_return detail_session_mgr::make_error_response(
                    request, http::status::conflict, "This session already has a GET stream");
            }
            if (session->get_stream.empty()) {
                session->get_stream = std::to_string(++session->streams);
            }
            legacy->generation = ++session->get_generation;
            session->get_timer = std::move(signal);
            session->get_events.clear();
            // An event with an id and no data lets a 2025-11-25 client resume a stream that has
            // carried nothing yet.
            if (primes) {
                auto id = session->event_store.append(std::string(), session->get_stream);
                legacy->replay.emplace_back(std::move(id), std::string());
                legacy->retry = legacy_stream_options_.sse_retry;
            }
            for (auto& held : session->held_get_messages) {
                auto id = session->event_store.append(held, session->get_stream);
                legacy->replay.emplace_back(std::move(id), std::move(held));
            }
            session->held_get_messages.clear();
            // The held messages' charge moves to this request until they are written.
            bytes.adopt(session->held_get_bytes);
            legacy->replay_charge = std::exchange(session->held_get_bytes, 0);
        }
        legacy->session = std::move(session);
        co_return legacy;
    }

    /// Whether @p message may be held for the session's first GET stream, charging it to the
    /// connection budget when it may. The caller holds the session's response_mutex.
    static bool hold_for_first_get(detail_session_mgr::SessionRuntime& session,
                                   const std::string& message, std::size_t max_queued,
                                   std::size_t max_queued_bytes) {
        if (session.held_get_messages.size() >= max_queued || message.size() > max_queued_bytes ||
            session.held_get_bytes > max_queued_bytes - message.size()) {
            return false;
        }
        detail::BudgetLease charge(session.budget->bytes,
                                   session.budget->bytes_limit.load(std::memory_order_relaxed));
        if (!charge.grow_to(message.size())) {
            return false;
        }
        session.held_get_bytes += charge.keep();
        return true;
    }

    static void signal_timer(const std::shared_ptr<boost::asio::steady_timer>& timer) {
        boost::asio::dispatch(timer->get_executor(), [timer] { (void)timer->cancel(); });
    }

    /// Routes a message the session's server wrote: a response to the stream of its POST, which
    /// it ends; a message written as related to a request still waiting, to that request's stream;
    /// and any other message to the GET stream, or, when no GET opened one, to the stream of the
    /// only POST waiting. With several waiting it travels on the stream of the next response, and
    /// with none waiting it is held for the stream the first GET opens.
    /// Every event is stored in the event store, so a resume finds it; a connection serving the
    /// stream also gets it, up to @p max_queued not yet written. A message held for the first GET
    /// counts against @p max_queued and @p max_queued_bytes too.
    static void dispatch_response_to_pending(detail_session_mgr::SessionRuntime* session,
                                             std::string message, bool json_only,
                                             const std::string* related_request, std::size_t max_queued,
                                             std::size_t max_queued_bytes,
                                             detail::StreamCounters& counters) {
        // Routing needs only the id and whether a result or error is present, so the message is
        // scanned rather than parsed; the id alone is parsed, to key it as its request was keyed.
        // Until a message with a result has gone by, the session's initialize has not succeeded.
        const bool established = session->established.load(std::memory_order_acquire);
        bool is_response = false;
        std::string request_id_key;
        if (const auto envelope =
                detail::scan_jsonrpc_envelope(message, detail::EnvelopeScan::eOwnAnswer)) {
            if (!established) {
                session->established.store(envelope->has_result, std::memory_order_release);
            }
            is_response = !envelope->id.empty() && envelope->has_result_or_error;
            if (is_response) {
                const auto id = nlohmann::json::parse(envelope->id, nullptr, false);
                if (id.is_discarded()) {
                    return;
                }
                request_id_key = mcp::detail::dump_json(id);
            }
        } else {
            const auto message_json = nlohmann::json::parse(message, nullptr, false);
            if (!established) {
                // The scan declined this message, so it is read with the limits of peer input.
                const auto parsed = detail::parse_peer_json(message);
                session->established.store(parsed.is_object() && parsed.contains("result"),
                                           std::memory_order_release);
            }
            if (message_json.is_discarded() || !message_json.is_object()) {
                return;
            }
            is_response = message_json.contains("id") &&
                          (message_json.contains("result") || message_json.contains("error"));
            if (is_response) {
                request_id_key = mcp::detail::dump_json(message_json.at("id"));
            }
        }
        std::shared_ptr<boost::asio::steady_timer> timer_to_signal;

        {
            std::scoped_lock lock(session->response_mutex);

            // An event is stored under the stream it is sent on, so a resume of one stream replays
            // nothing that another stream carried.
            const auto send_on = [session, max_queued, &counters, &timer_to_signal](
                                     detail_session_mgr::PendingResponse& pending, std::string event) {
                auto event_id = session->event_store.append(event, pending.stream);
                if (pending.detached) {
                    return;
                }
                if (pending.stream_events.size() >= max_queued) {
                    counters.dropped_notifications.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                pending.stream_events.emplace_back(std::move(event_id), std::move(event));
                timer_to_signal = pending.ready_timer;
            };

            if (!is_response) {
                if (json_only) {
                    return;
                }
                const auto related = related_request != nullptr
                                         ? session->pending_responses.find(*related_request)
                                         : session->pending_responses.end();
                if (related != session->pending_responses.end()) {
                    send_on(related->second, std::move(message));
                } else if (!session->get_stream.empty()) {
                    auto event_id = session->event_store.append(message, session->get_stream);
                    if (session->get_timer) {
                        if (session->get_events.size() >= max_queued) {
                            counters.dropped_notifications.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            session->get_events.emplace_back(std::move(event_id), std::move(message));
                            timer_to_signal = session->get_timer;
                        }
                    }
                } else if (session->pending_responses.size() == 1) {
                    send_on(session->pending_responses.begin()->second, std::move(message));
                } else if (!session->pending_responses.empty()) {
                    session->unassigned_stream_events.push_back(std::move(message));
                } else if (hold_for_first_get(*session, message, max_queued, max_queued_bytes)) {
                    session->held_get_messages.push_back(std::move(message));
                } else {
                    counters.dropped_notifications.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                auto pending_it = session->pending_responses.find(request_id_key);
                if (pending_it == session->pending_responses.end()) {
                    session->unassigned_stream_events.clear();
                    return;
                }

                if (!json_only) {
                    for (auto& event : session->unassigned_stream_events) {
                        send_on(pending_it->second, std::move(event));
                    }
                    session->unassigned_stream_events.clear();
                    // The response always reaches the connection, which needs it to end the stream.
                    auto event_id = session->event_store.append(message, pending_it->second.stream);
                    if (!pending_it->second.detached) {
                        pending_it->second.stream_events.emplace_back(std::move(event_id), message);
                    }
                }

                if (pending_it->second.detached) {
                    // No request waits for it: a resume finds the response in the event store.
                    session->pending_responses.erase(pending_it);
                    return;
                }
                pending_it->second.response_body = std::move(message);
                pending_it->second.response_ready = true;
                timer_to_signal = pending_it->second.ready_timer;
            }
        }

        if (timer_to_signal) {
            signal_timer(timer_to_signal);
        }
    }

    static detail_session_mgr::PendingResult consume_pending_response(
        detail_session_mgr::SessionRuntime* session, const std::string& request_id_key) {
        std::scoped_lock lock(session->response_mutex);
        auto pending_it = session->pending_responses.find(request_id_key);
        if (pending_it == session->pending_responses.end()) {
            return {};
        }
        detail_session_mgr::PendingResult result{
            .response_body = std::move(pending_it->second.response_body),
            .stream_events = std::move(pending_it->second.stream_events),
        };
        session->pending_responses.erase(pending_it);
        return result;
    }
};  // namespace mcp

StreamableHttpSessionManager::StreamableHttpSessionManager(const Executor& executor, std::string host,
                                                           unsigned short port, ServerFactory factory,
                                                           std::size_t event_store_capacity,
                                                           std::size_t event_store_max_bytes)
    : impl_(std::make_shared<Impl>(executor.get(), std::move(host), port, std::move(factory),
                                   event_store_capacity, event_store_max_bytes)) {}

StreamableHttpSessionManager::StreamableHttpSessionManager(const Executor& executor, std::string host,
                                                           unsigned short port, Server& server,
                                                           std::size_t event_store_capacity,
                                                           std::size_t event_store_max_bytes)
    : StreamableHttpSessionManager(
          executor, std::move(host), port,
          [&server](const Executor&) { return server.session_server(); }, event_store_capacity,
          event_store_max_bytes) {
    // The manager does not own the server, which the application keeps alive. The deleter does
    // nothing, and the pointer still has a control block, so copies and weak pointers of it behave
    // as those of any other server.
    set_modern_server(std::shared_ptr<Server>(&server, [](Server*) {}));
    impl_->served_server_ = &server;
    impl_->served_run_control_ = server.run_control();
}

StreamableHttpSessionManager::~StreamableHttpSessionManager() {
    try {
        close();
    } catch (...) {
        (void)0;
    }
}

namespace detail {

struct CustomRouteAccess {
    static void set(StreamableHttpSessionManager& manager, CustomRequestHandler handler) {
        auto& impl = *manager.impl_;
        std::scoped_lock lock(impl.configuration_mutex_);
        impl.ensure_configurable();
        impl.custom_handler = std::move(handler);
    }
};

struct RunAccess {
    static void leave_stop(StreamableHttpSessionManager& manager) {
        manager.impl_->served_run_control_.reset();
    }
};

void leave_stop_to_run(StreamableHttpSessionManager& manager) { RunAccess::leave_stop(manager); }

}  // namespace detail

void set_custom_request_handler(StreamableHttpSessionManager& manager, CustomRequestHandler handler) {
    detail::CustomRouteAccess::set(manager, std::move(handler));
}

unsigned short StreamableHttpSessionManager::port() const { return impl_->port; }

void StreamableHttpSessionManager::set_allowed_origins(std::vector<std::string> origins) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->allowed_origins_.clear();
    impl_->allowed_origins_.reserve(origins.size());
    for (auto& origin : origins) {
        impl_->allowed_origins_.insert(std::move(origin));
    }
    impl_->allow_all_origins_ = false;
}

void StreamableHttpSessionManager::set_allow_all_origins(bool allow_all) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->allow_all_origins_ = allow_all;
}

void StreamableHttpSessionManager::set_allowed_hosts(const std::vector<std::string>& hosts) {
    detail::HostPolicy policy(hosts);
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->host_policy_ = std::move(policy);
}

void StreamableHttpSessionManager::set_tls(const TlsServerOptions& options) {
    set_tls(TlsServerContext::create(options));
}

void StreamableHttpSessionManager::set_tls(std::shared_ptr<const TlsServerContext> context) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    if (!impl_->listening_started_ || impl_->closed.load(std::memory_order_acquire)) {
        impl_->ensure_configurable();
    } else if (!context || !impl_->tls_) {
        throw std::logic_error(
            "StreamableHttpSessionManager can switch between TLS and plain TCP only before listen()");
    }
    impl_->tls_ = std::move(context);
}

void StreamableHttpSessionManager::set_connection_limits(const HttpConnectionLimits& limits) {
    if (limits.max_requests == 0 || limits.max_request_bytes == 0) {
        throw std::invalid_argument("HTTP connection limits must allow a request");
    }
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->connection_limits_ = limits;
    impl_->budget_->bytes_limit.store(limits.max_request_bytes, std::memory_order_relaxed);
}

void StreamableHttpSessionManager::set_bearer_token_validator(BearerTokenValidator validator) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    if (validator && impl_->async_bearer_token_validator_) {
        throw std::logic_error("StreamableHttpSessionManager accepts one bearer token validator");
    }
    impl_->bearer_token_validator_ = std::move(validator);
}

void StreamableHttpSessionManager::set_async_bearer_token_validator(
    AsyncBearerTokenValidator validator) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    if (validator && impl_->bearer_token_validator_) {
        throw std::logic_error("StreamableHttpSessionManager accepts one bearer token validator");
    }
    impl_->async_bearer_token_validator_ = std::move(validator);
}

void StreamableHttpSessionManager::set_max_request_body_bytes(std::size_t max_bytes) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    if (max_bytes == 0) {
        throw std::invalid_argument("Maximum request body size must be greater than zero");
    }
    impl_->max_request_body_bytes_ = max_bytes;
}

void StreamableHttpSessionManager::set_bearer_challenge(BearerChallengeConfig challenge) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    auto rendered = impl_->render_challenge(challenge);
    impl_->bearer_challenge_ = std::move(challenge);
    impl_->www_authenticate_value_ = std::move(rendered);
}

void StreamableHttpSessionManager::set_scope_requirements(ScopeRequirementProvider provider) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->scope_requirements_ = std::move(provider);
}

void StreamableHttpSessionManager::set_protected_resource_metadata(
    ProtectedResourceMetadataConfig metadata) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    if (metadata.resource.empty()) {
        throw std::invalid_argument("Protected-resource metadata requires a resource URL");
    }

    auto metadata_url = protected_resource_metadata_url(metadata);
    auto document = format_protected_resource_metadata(metadata);
    auto challenge = impl_->bearer_challenge_;
    if (challenge.resource_metadata.empty()) {
        challenge.resource_metadata = std::move(metadata_url);
    }
    auto rendered = format_www_authenticate(challenge);

    auto document_path = protected_resource_metadata_path(metadata);

    impl_->protected_resource_metadata_ = std::move(metadata);
    impl_->protected_resource_metadata_path_ = std::move(document_path);
    impl_->protected_resource_metadata_body_ = std::move(document);
    impl_->www_authenticate_value_ = std::move(rendered);
}

void StreamableHttpSessionManager::set_unauthenticated_paths(std::vector<std::string> paths) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->unauthenticated_paths_.clear();
    impl_->unauthenticated_paths_.reserve(paths.size());
    for (auto& path : paths) {
        impl_->unauthenticated_paths_.insert(std::move(path));
    }
}

void StreamableHttpSessionManager::set_session_limits(const SessionLimits& limits) {
    if (limits.max_sessions == 0) {
        throw std::invalid_argument("The session limit must be at least 1");
    }
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->session_limits = limits;
}

std::size_t StreamableHttpSessionManager::session_count() const {
    std::size_t count = 0;
    {
        std::shared_lock lock(impl_->sessions_mutex_);
        count = impl_->sessions.size();
    }
    return impl_->legacy_sse_ ? count + impl_->legacy_sse_->size() : count;
}

void StreamableHttpSessionManager::set_json_only(bool json_only) {
    impl_->json_only_mode_->store(json_only, std::memory_order_release);
}

void StreamableHttpSessionManager::set_stateless_json_mode(bool enabled) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->stateless_json_mode_ = enabled;
    if (enabled) {
        impl_->json_only_mode_->store(true, std::memory_order_release);
    }
}

void StreamableHttpSessionManager::set_tool_executor(const Executor& exec) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    if (impl_->served_server_ != nullptr) {
        impl_->served_server_->set_handler_executor(exec);
        return;
    }
    impl_->tool_executor_ = exec.get();
}

void StreamableHttpSessionManager::set_protocol_policy(ServerProtocolPolicy policy) {
    policy.validate();
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    if (impl_->served_server_ != nullptr) {
        impl_->served_server_->set_protocol_policy(policy);
    }
    impl_->protocol_policy_ = std::move(policy);
}

void StreamableHttpSessionManager::set_modern_server(std::shared_ptr<Server> server) {
    if (!server) {
        throw std::invalid_argument("The modern server must not be null");
    }
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    std::scoped_lock server_lock(impl_->modern_server_mutex_);
    impl_->modern_server_ = std::move(server);
}

std::shared_ptr<Server> StreamableHttpSessionManager::modern_server() { return impl_->modern_server(); }

std::uint64_t StreamableHttpSessionManager::header_mismatch_rejections() const {
    return impl_->header_mismatch_rejections_.load(std::memory_order_relaxed);
}

void StreamableHttpSessionManager::set_stream_options(StreamOptions options) {
    detail::check_stream_options(options);
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->stream_options_ = options;
}

void StreamableHttpSessionManager::set_legacy_sse(LegacySseOptions options) {
    const auto check_path = [](std::string_view path) {
        if (path.empty() || path.front() != '/' ||
            path.find_first_of("?# \t\r\n") != std::string_view::npos) {
            throw std::invalid_argument(
                "A legacy SSE path starts with / and holds no query, fragment or space");
        }
    };
    check_path(options.sse_path);
    check_path(options.message_path);
    if (options.sse_path == options.message_path) {
        throw std::invalid_argument("The legacy SSE paths of the stream and the messages differ");
    }
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->legacy_sse_ = std::make_unique<detail::LegacySseSessions>(std::move(options));
}

void StreamableHttpSessionManager::set_legacy_stream_options(LegacyStreamOptions options) {
    detail::check_legacy_stream_options(options);
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->legacy_stream_options_ = options;
}

StreamStats StreamableHttpSessionManager::stream_stats() const {
    return impl_->stream_counters_->snapshot();
}

Executor StreamableHttpSessionManager::get_executor() const { return Executor(impl_->executor); }

void StreamableHttpSessionManager::set_connection_executors(const std::vector<Executor>& executors) {
    std::scoped_lock lock(impl_->configuration_mutex_);
    impl_->ensure_configurable();
    impl_->connection_executors_.clear();
    impl_->connection_executors_.reserve(executors.size());
    for (const auto& executor : executors) {
        impl_->connection_executors_.push_back(executor.get());
    }
}

std::vector<Executor> StreamableHttpSessionManager::connection_executors() const {
    std::scoped_lock lock(impl_->configuration_mutex_);
    if (impl_->connection_executors_.empty()) {
        return {Executor(impl_->executor)};
    }
    return {impl_->connection_executors_.begin(), impl_->connection_executors_.end()};
}

Task<void> StreamableHttpSessionManager::drain(std::chrono::milliseconds timeout) {
    if (timeout < std::chrono::milliseconds::zero()) {
        throw std::invalid_argument(
            "StreamableHttpSessionManager::drain() needs a timeout of at least zero");
    }
    Impl::begin_drain(impl_);
    return wait_until_drained(impl_, timeout);
}

Task<void> StreamableHttpSessionManager::wait_until_drained(std::shared_ptr<Impl> impl,
                                                            std::chrono::milliseconds timeout) {
    timeout = std::min(timeout, mcp::detail::constants::drain::g_MAX_TIMEOUT);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const auto executor = co_await boost::asio::this_coro::executor;
    boost::asio::steady_timer timer(executor);
    for (;;) {
        // A stream that was still being opened when the drain began is ended on the next pass.
        if (impl->holds_streams()) {
            impl->end_streams_for_drain();
        }
        if (impl->requests_in_flight() == 0) {
            co_return;
        }
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::steady_clock::duration::zero()) {
            co_return;
        }
        timer.expires_after(std::min<std::chrono::steady_clock::duration>(
            remaining, mcp::detail::constants::drain::g_POLL_INTERVAL));
        boost::system::error_code ignored;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
    }
}

void StreamableHttpSessionManager::close() { close_impl(impl_); }

void StreamableHttpSessionManager::close_impl(const std::shared_ptr<Impl>& impl) {
    {
        std::scoped_lock lock(impl->configuration_mutex_);
        if (impl->closed.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
    }

    boost::asio::post(impl->listener_strand, [impl] {
        boost::system::error_code ec;
        (void)impl->acceptor.cancel(ec);
        (void)impl->acceptor.close(ec);
        impl->expiry_timer.cancel();
    });
    impl->close_active_connections();
    if (impl->legacy_sse_) {
        impl->legacy_sse_->close();
    }

    std::vector<std::shared_ptr<detail_session_mgr::SessionRuntime>> active_sessions;
    {
        std::unique_lock lock(impl->sessions_mutex_);
        active_sessions.reserve(impl->sessions.size());
        for (auto& [id, session] : impl->sessions) {
            (void)id;
            active_sessions.push_back(std::move(session));
        }
        impl->sessions.clear();
    }

    for (const auto& session : active_sessions) {
        std::vector<std::shared_ptr<boost::asio::steady_timer>> timers;
        {
            std::scoped_lock lock(session->response_mutex);
            timers.reserve(session->pending_responses.size());
            for (auto& [key, pending] : session->pending_responses) {
                (void)key;
                pending.response_ready = true;
                timers.push_back(pending.ready_timer);
            }
        }
        for (const auto& timer : timers) {
            Impl::signal_timer(timer);
        }
        if (session->pipe) {
            session->pipe->close();
        }
    }

    // No retry can reach the modern server through this endpoint any more.
    std::shared_ptr<Server> modern_server;
    {
        std::scoped_lock lock(impl->modern_server_mutex_);
        modern_server = impl->modern_server_;
    }
    if (modern_server) {
        modern_server->abandon_waiting_handlers();
    }
}

Task<void> StreamableHttpSessionManager::listen() {
    auto impl = impl_;
    // A closed manager starts no sweep: close() has already cancelled the timer it would wait on.
    if (impl->begin_listening()) {
        boost::asio::co_spawn(impl->listener_strand, Impl::expire_idle_sessions(impl),
                              boost::asio::detached);
    }
    auto listening =
        boost::asio::co_spawn(impl->listener_strand, listen_impl(impl), boost::asio::use_awaitable);
    if (!impl->served_run_control_) {
        return listening;
    }
    return listen_as_run(std::move(impl), std::move(listening));
}

Task<void> StreamableHttpSessionManager::listen_as_run(std::shared_ptr<Impl> impl,
                                                       Task<void> listening) {
    // A run of the served server while it listens: Server::stop() closes the manager, on its own
    // executor and without waiting, as RunControl asks.
    const auto registration = impl->served_run_control_->add([weak = std::weak_ptr<Impl>(impl)] {
        if (auto alive = weak.lock()) {
            boost::asio::post(alive->executor, [alive] { close_impl(alive); });
        }
    });
    co_await std::move(listening);
}

Task<void> StreamableHttpSessionManager::listen_impl(std::shared_ptr<Impl> impl) {
    for (;;) {
        // A draining manager still accepts: what finishes a request in flight may come on a new
        // connection.
        if (impl->closed.load(std::memory_order_acquire)) {
            co_return;
        }

        boost::asio::ip::tcp::socket socket(impl->listener_strand);
        bool retry = false;
        try {
            socket = co_await impl->acceptor.async_accept(boost::asio::use_awaitable);
        } catch (const boost::system::system_error& err) {
            if (impl->closed.load(std::memory_order_acquire) ||
                err.code() == boost::asio::error::operation_aborted) {
                co_return;
            }
            if (!detail::accept_failure_can_pass(err.code())) {
                throw TransportError(TransportError::Kind::eConnect,
                                     "StreamableHttpSessionManager could not accept a connection: " +
                                         err.code().message(),
                                     err.code());
            }
            retry = true;
        }
        if (retry) {
            boost::asio::steady_timer pause(impl->listener_strand,
                                            mcp::detail::constants::accept_retry::g_DELAY);
            boost::system::error_code ignored;
            co_await pause.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
            continue;
        }

        const auto max_connections =
            detail::resolved_max_connections(impl->current_connection_limits().max_connections);
        if (impl->budget_->connections.fetch_add(1, std::memory_order_relaxed) >= max_connections) {
            // Closed at once, so the descriptor is free again for a connection that can be served.
            impl->budget_->connections.fetch_sub(1, std::memory_order_relaxed);
            boost::system::error_code ignored;
            (void)socket.close(ignored);
            continue;
        }
        boost::system::error_code endpoint_error;
        const auto protocol = socket.local_endpoint(endpoint_error).protocol();
        if (endpoint_error) {
            impl->budget_->connections.fetch_sub(1, std::memory_order_relaxed);
            boost::system::error_code ignored;
            (void)socket.close(ignored);
            continue;
        }
        // The connection keeps this context, whatever set_tls() installs during its handshake.
        const auto tls = impl->current_tls();
        std::chrono::milliseconds handshake_timeout{};
        if (tls) {
            const auto limits = detail::TlsContextAccess::limits(*tls);
            handshake_timeout = limits.handshake_timeout;
            const auto limit =
                detail::resolved_max_pending_handshakes(limits.max_pending_handshakes, max_connections);
            if (!detail::take_handshake_slot(impl->pending_handshakes_, limit)) {
                // As past the connection limit: a client that never finishes its handshake must
                // not keep others from being accepted.
                impl->budget_->connections.fetch_sub(1, std::memory_order_relaxed);
                boost::system::error_code ignored;
                (void)socket.close(ignored);
                continue;
            }
        }
        const auto& loops = impl->connection_executors_;
        auto conn_strand = detail::make_strand_executor(
            loops.empty() ? impl->executor : loops[impl->next_connection_executor_++ % loops.size()]);
        auto native_handle = socket.release();
        boost::asio::ip::tcp::socket conn_socket(conn_strand, protocol, native_handle);
        auto connection = tls ? std::make_shared<Impl::Connection>(
                                    std::move(conn_socket), detail::TlsContextAccess::native(*tls))
                              : std::make_shared<Impl::Connection>(std::move(conn_socket));
        if (!impl->register_connection(connection)) {
            impl->budget_->connections.fetch_sub(1, std::memory_order_relaxed);
            Impl::request_connection_close(connection);
            co_return;
        }
        boost::asio::co_spawn(
            conn_strand,
            [impl, connection, conn_strand,
             handshake_timeout]() mutable -> boost::asio::awaitable<void> {
                try {
                    co_await impl->handle_connection(connection, conn_strand, handshake_timeout);
                } catch (...) {
                    impl->unregister_connection(connection);
                    impl->budget_->connections.fetch_sub(1, std::memory_order_relaxed);
                    throw;
                }
                impl->unregister_connection(connection);
                impl->budget_->connections.fetch_sub(1, std::memory_order_relaxed);
            },
            [](const std::exception_ptr&) {
                // Connection errors (EOF, client disconnect) are normal;
                // handled per-connection, not propagated to the accept loop.
            });
    }
}

}  // namespace mcp
