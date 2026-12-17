// A client made through the C interface (mcp/c/mcp.h), with C++ servers as its peers.

#include "support/c_api.hpp"
#include "support/hang_guard.hpp"
#include "support/loopback_server.hpp"
#include "support/stalling_server.hpp"

#include "mcp/c/mcp.h"
#include "mcp/core/async.hpp"
#include "mcp/core/constants.hpp"
#include "mcp/server/server.hpp"
#include "mcp/transport/http_session_manager.hpp"

#include <gtest/gtest.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/http.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef MCP_TEST_STDIO_SERVER
#error "MCP_TEST_STDIO_SERVER must name the stdio test server executable"
#endif

namespace c_api_client_test {

namespace jsonrpc = mcp::constants::jsonrpc;

namespace {

using c_api_test::CppServer;
using c_api_test::g_max_json_depth;
using c_api_test::g_not_utf8;
using c_api_test::Guarded;
using c_api_test::nested_json;
using c_api_test::Signal;
using c_api_test::take_text;
using nlohmann::json;

const std::optional<std::string> g_logger{"worker"};

/// What a test tells the handlers of a Peer.
struct Controls {
    /// Set when the hold tool starts.
    Signal holding;
    /// Ends the hold tool.
    std::atomic<bool> release{false};
};

mcp::Tool tool_named(const char* name) {
    mcp::Tool tool;
    tool.name = name;
    tool.inputSchema = json{{"type", "object"}};
    return tool;
}

mcp::Task<json> log_twice(mcp::Context& ctx) {
    co_await ctx.log(mcp::LoggingLevel::eInfo, "quiet", g_logger);
    co_await ctx.log(mcp::LoggingLevel::eError, "loud");
    co_return json(mcp::make_tool_text_result("logged"));
}

mcp::ElicitRequestParams name_question() {
    mcp::ElicitRequestFormParams form;
    form.message = "Who are you?";
    form.requestedSchema = json::parse(c_api_test::g_name_form);
    return form;
}

/// Asks the name form and answers with what came back, or with the failure, as JSON text.
mcp::Task<json> ask_name(mcp::Context& ctx) {
    const auto question = std::make_shared<const mcp::ElicitRequestParams>(name_question());
    json outcome;
    try {
        const mcp::ElicitResult answer = co_await ctx.elicit(*question);
        outcome = {{"action", json(answer.action)}, {"content", answer.content.value_or(nullptr)}};
    } catch (const std::exception& error) {
        outcome = {{"error", error.what()}};
    }
    co_return json(mcp::make_tool_text_result(outcome.dump()));
}

/// Answers once the test releases it or the request is cancelled.
mcp::Task<json> hold(mcp::Context& ctx, Controls& controls) {
    controls.holding.set();
    while (!controls.release.load() && !ctx.is_cancelled()) {
        boost::asio::steady_timer timer(co_await boost::asio::this_coro::executor,
                                        std::chrono::milliseconds(2));
        co_await timer.async_wait(boost::asio::use_awaitable);
    }
    co_return json(mcp::make_tool_text_result("released"));
}

/// A C++ server over HTTP for a C client to talk to.
class Peer {
   public:
    /// @param modern Whether the session a C client gets is a 2026-07-28 one.
    explicit Peer(bool modern) : served_(modern) {
        auto& server = served_.server();
        server.add_raw_tool(tool_named("describe"), [](const json& arguments) -> json {
            mcp::CallToolResult result;
            result.content.emplace_back(mcp::TextContent{.text = "first"});
            result.content.emplace_back(mcp::TextContent{.text = arguments.dump()});
            result.structuredContent = json{{"sum", 3}};
            return json(result);
        });
        server.add_raw_tool(tool_named("plain"), [](const json&) -> json {
            return json(mcp::make_tool_text_result("only text"));
        });
        server.add_raw_tool(tool_named("fail"), [](const json&) -> json {
            return json(mcp::make_tool_error_result("it broke"));
        });
        server.add_raw_tool(tool_named("log"), [](mcp::Context& ctx, const json&) -> mcp::Task<json> {
            return log_twice(ctx);
        });
        server.add_raw_tool(tool_named("ask"), [](mcp::Context& ctx, const json&) -> mcp::Task<json> {
            return ask_name(ctx);
        });
        server.add_raw_tool(
            tool_named("hold"),
            [this](mcp::Context& ctx, const json&) -> mcp::Task<json> { return hold(ctx, controls_); });
        server.add_text_resource("test://greeting", "greeting", [] { return std::string("hello"); });
        server.add_text_prompt("greet", "Greets someone",
                               {mcp::PromptArgument{"name", "Who to greet", true}},
                               [](const std::map<std::string, std::string>& arguments) {
                                   return "Hello, " + arguments.at("name");
                               });
        server.capabilities().logging = json::object();
        server.capabilities().tools->listChanged = true;
    }
    ~Peer() {
        // Before the server stops, which waits for the handlers in progress.
        controls_.release = true;
    }
    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;
    Peer(Peer&&) = delete;
    Peer& operator=(Peer&&) = delete;

    /// For a test whose client never answers a 2026-07-28 question: the server's handler stops
    /// waiting for the answer, which stopping the server would otherwise wait for. Call it
    /// before start().
    void expire_questions_soon() {
        mcp::MrtrOptions waiting;
        waiting.ttl = std::chrono::milliseconds(50);
        served_.server().set_mrtr_options(std::move(waiting));
    }

    void start(std::function<void(mcp::StreamableHttpSessionManager&)> configure = {}) {
        served_.start(std::move(configure));
    }

    [[nodiscard]] mcp::Server& server() { return served_.server(); }
    [[nodiscard]] Controls& controls() { return controls_; }
    [[nodiscard]] std::string url() const { return served_.url(); }

   private:
    Controls controls_;
    CppServer served_;
};

/**
 * @brief An HTTP server of sessions that begin with initialize, which answers each tools/call with
 *        an event stream of the notifications it was given and then an empty result.
 *
 * @details For messages that mcp::Server does not send.
 */
class RawPeer {
   public:
    /// @param results The result to answer each method named with, in place of the answers above.
    explicit RawPeer(std::vector<json> notifications, std::map<std::string, json> results = {})
        : server_(io_ctx_), notifications_(std::move(notifications)), results_(std::move(results)) {
        server_.set_handler([this](const Request& request) { return answer(request); });
        boost::asio::co_spawn(io_ctx_, server_.serve(g_requests), boost::asio::detached);
        thread_ = std::thread([this] { io_ctx_.run(); });
    }
    ~RawPeer() {
        boost::asio::post(io_ctx_, [this] { server_.close(); });
        thread_.join();
    }
    RawPeer(const RawPeer&) = delete;
    RawPeer& operator=(const RawPeer&) = delete;
    RawPeer(RawPeer&&) = delete;
    RawPeer& operator=(RawPeer&&) = delete;

    [[nodiscard]] std::string url() const { return server_.base_url() + "/mcp"; }

   private:
    using Request = boost::beast::http::request<boost::beast::http::string_body>;
    using Response = boost::beast::http::response<boost::beast::http::string_body>;

    /// More requests than a test makes.
    static constexpr int g_requests = 100;

    [[nodiscard]] Response answer(const Request& request) const {
        namespace http = boost::beast::http;
        Response response{http::status::ok, 11};
        // The server reads one request from each connection.
        response.keep_alive(false);
        const json message = json::parse(request.body(), nullptr, false);
        if (request.method() != http::verb::post || !message.is_object()) {
            response.result(http::status::method_not_allowed);
            return response;
        }
        if (!message.contains("id")) {
            response.result(http::status::accepted);
            return response;
        }
        const std::string method = message.value("method", "");
        json reply{{"jsonrpc", "2.0"}, {"id", message["id"]}};
        const auto given = results_.find(method);
        if (method == "tools/call") {
            reply["result"] =
                given != results_.end() ? given->second : json{{"content", json::array()}};
            response.set(http::field::content_type, "text/event-stream");
            for (const auto& notification : notifications_) {
                response.body() += "event: message\ndata: " + notification.dump() + "\n\n";
            }
            response.body() += "event: message\ndata: " + reply.dump() + "\n\n";
            return response;
        }
        if (given != results_.end()) {
            reply["result"] = given->second;
        } else if (method == "initialize") {
            reply["result"] = {{"protocolVersion", "2025-11-25"},
                               {"capabilities", {{"tools", json::object()}}},
                               {"serverInfo", {{"name", "raw-peer"}, {"version", "1.0"}}}};
        } else {
            reply["error"] = {{"code", jsonrpc::g_METHOD_NOT_FOUND}, {"message", "Method not found"}};
        }
        response.set(http::field::content_type, "application/json");
        response.body() = reply.dump();
        return response;
    }

    boost::asio::io_context io_ctx_;
    mcp_test::LoopbackServer server_;
    std::vector<json> notifications_;
    std::map<std::string, json> results_;
    std::thread thread_;
};

/// A C client that is destroyed with the test.
class CClient {
   public:
    explicit CClient(const std::string& url, const char* bearer_token = nullptr) {
        EXPECT_EQ(mcp_client_create_http(url.c_str(), bearer_token, &client_), MCP_OK);
    }
    explicit CClient(const std::vector<const char*>& argv) {
        EXPECT_EQ(mcp_client_create_stdio(argv.data(), &client_), MCP_OK);
    }
    ~CClient() { destroy(); }
    CClient(const CClient&) = delete;
    CClient& operator=(const CClient&) = delete;
    CClient(CClient&&) = delete;
    CClient& operator=(CClient&&) = delete;

    [[nodiscard]] mcp_client* get() const { return client_; }

    void connect() const {
        ASSERT_EQ(mcp_client_connect(client_, "c-client", "1.0"), MCP_OK) << mcp_last_error_message();
    }

    mcp_status destroy() {
        const mcp_status status = mcp_client_destroy(client_);
        if (status == MCP_OK) {
            client_ = nullptr;
        }
        return status;
    }

    /// Gives the client to the caller, who destroys it.
    [[nodiscard]] mcp_client* release() { return std::exchange(client_, nullptr); }

   private:
    mcp_client* client_ = nullptr;
};

/// What mcp_client_call_tool() gave.
struct Called {
    mcp_status status = MCP_ERROR;
    bool is_error = false;
    std::vector<std::string> texts;
    /// The structured content, or "(null)" when the result has none.
    std::string structured;
    json whole;
    /// The last error, for a status other than MCP_OK.
    std::string message;
    std::int32_t code = 0;
    std::string data;
};

Called call(mcp_client* client, const char* name, const char* arguments = nullptr) {
    Called called;
    mcp_tool_result* result = nullptr;
    called.status = mcp_client_call_tool(client, name, arguments, &result);
    if (called.status != MCP_OK) {
        called.message = mcp_last_error_message();
        called.code = mcp_last_error_code();
        called.data = mcp_last_error_data() != nullptr ? mcp_last_error_data() : "(null)";
        EXPECT_EQ(result, nullptr);
        return called;
    }
    called.is_error = mcp_tool_result_is_error(result) == 1;
    for (std::size_t i = 0; i < mcp_tool_result_text_count(result); ++i) {
        called.texts.emplace_back(mcp_tool_result_text(result, i));
    }
    EXPECT_EQ(mcp_tool_result_text(result, called.texts.size()), nullptr);
    const char* structured = mcp_tool_result_structured(result);
    called.structured = structured != nullptr ? structured : "(null)";
    called.whole = json::parse(mcp_tool_result_json(result));
    mcp_tool_result_free(result);
    return called;
}

/// The values of @p key in the objects of the array @p list.
std::vector<std::string> values_of(const json& list, const char* key) {
    std::vector<std::string> values;
    for (const auto& entry : list) {
        values.push_back(entry.value(key, ""));
    }
    std::sort(values.begin(), values.end());
    return values;
}

/// What the ask tool reports: the answer the server got, or its failure.
json outcome_of(const Called& called) {
    return called.texts.empty() ? json() : json::parse(called.texts.front());
}

/// An elicitation callback as a function that may capture.
using Answerer = std::function<void(mcp_elicitation*, const std::string&, const std::string&)>;

void run_answerer(mcp_elicitation* request, const char* message, const char* requested_schema_json,
                  void* user_data) {
    (*static_cast<const Answerer*>(user_data))(request, message, requested_schema_json);
}

void record_log(mcp_log_level level, const char* logger, const char* data_json, void* user_data) {
    static_cast<Guarded<std::vector<std::string>>*>(user_data)->update(
        [&](std::vector<std::string>& seen) {
            seen.push_back(std::to_string(level) + "|" + (logger != nullptr ? logger : "(null)") + "|" +
                           data_json);
        });
}

/// A port of this machine that nothing listens on.
std::uint16_t closed_port() {
    boost::asio::io_context io_ctx;
    const boost::asio::ip::tcp::acceptor acceptor(
        io_ctx, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
    return acceptor.local_endpoint().port();
}

class CApiClientEraTest : public ::testing::TestWithParam<bool> {
   protected:
    [[nodiscard]] static bool modern() { return GetParam(); }
};

}  // namespace

TEST(CApiClientTest, ACommandWithoutAProgramIsRefused) {
    const char* const argv[] = {nullptr};
    mcp_client* client = nullptr;
    EXPECT_EQ(mcp_client_create_stdio(argv, &client), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(client, nullptr);
}

TEST(CApiClientTest, AUrlThatIsNoHttpUrlIsRefused) {
    for (const char* url : {"", "ftp://127.0.0.1/mcp", "127.0.0.1:8080/mcp", "http://",
                            "http://127.0.0.1/mcp HTTP/1.1\r\nX-Injected: yes"}) {
        mcp_client* client = nullptr;
        EXPECT_EQ(mcp_client_create_http(url, nullptr, &client), MCP_INVALID_ARGUMENT) << url;
        EXPECT_EQ(client, nullptr) << url;
    }
}

TEST(CApiClientTest, AUrlWithCredentialsPointsToTheBearerTokenArgument) {
    mcp_client* client = nullptr;
    ASSERT_EQ(mcp_client_create_http("http://user:secret@127.0.0.1/mcp", nullptr, &client),
              MCP_INVALID_ARGUMENT);
    const std::string message = mcp_last_error_message();
    EXPECT_NE(message.find("the bearer_token argument"), std::string::npos) << message;
    EXPECT_EQ(message.find("set_bearer_token_provider"), std::string::npos) << message;
}

TEST(CApiClientTest, ABearerTokenWithAControlCharacterIsRefused) {
    for (const char* token : {"abc\r\nX-Injected: 1", "abc\x7f"}) {
        mcp_client* client = nullptr;
        EXPECT_EQ(mcp_client_create_http("http://127.0.0.1:1/mcp", token, &client),
                  MCP_INVALID_ARGUMENT);
        EXPECT_EQ(client, nullptr);
        mcp_client_destroy(client);
    }
}

TEST(CApiClientTest, StringsThatAreNotUtf8AreRefused) {
    mcp_client* refused = nullptr;
    const std::string url = std::string("http://127.0.0.1/") + g_not_utf8;
    EXPECT_EQ(mcp_client_create_http(url.c_str(), nullptr, &refused), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_create_http("http://127.0.0.1/mcp", g_not_utf8, &refused),
              MCP_INVALID_ARGUMENT);
    EXPECT_EQ(refused, nullptr);

    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    EXPECT_EQ(mcp_client_on_notification(
                  client.get(), g_not_utf8, [](const char*, const char*, void*) {}, nullptr),
              MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_connect(client.get(), g_not_utf8, "1.0"), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_connect(client.get(), "c-client", g_not_utf8), MCP_INVALID_ARGUMENT);
    client.connect();
    char* text = nullptr;
    EXPECT_EQ(mcp_client_list_tools(client.get(), g_not_utf8, &text), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_list_resources(client.get(), g_not_utf8, &text), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_list_prompts(client.get(), g_not_utf8, &text), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_read_resource(client.get(), g_not_utf8, &text), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_get_prompt(client.get(), g_not_utf8, nullptr, &text), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(text, nullptr);
    EXPECT_EQ(call(client.get(), g_not_utf8).status, MCP_INVALID_ARGUMENT);
    EXPECT_STREQ(mcp_last_error_message(), "name is not valid UTF-8");
}

TEST(CApiClientTest, RequestsAreRefusedBeforeTheClientIsConnected) {
    const CClient client(c_api_test::http_url(closed_port()));
    mcp_tool_result* result = nullptr;
    char* text = nullptr;
    EXPECT_EQ(mcp_client_call_tool(client.get(), "describe", nullptr, &result), MCP_WRONG_STATE);
    EXPECT_EQ(result, nullptr);
    EXPECT_EQ(mcp_client_list_tools(client.get(), nullptr, &text), MCP_WRONG_STATE);
    EXPECT_EQ(text, nullptr);
    EXPECT_EQ(mcp_client_list_resources(client.get(), nullptr, &text), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_list_prompts(client.get(), nullptr, &text), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_read_resource(client.get(), "test://greeting", &text), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_get_prompt(client.get(), "greet", nullptr, &text), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_ping(client.get()), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_set_log_level(client.get(), MCP_LOG_INFO), MCP_WRONG_STATE);
}

TEST(CApiClientTest, SettingsAreRefusedOnceConnectWasCalled) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    client.connect();
    Answerer answerer = [](mcp_elicitation*, const std::string&, const std::string&) {};
    Guarded<std::vector<std::string>> logs;
    EXPECT_EQ(mcp_client_set_request_timeout_ms(client.get(), 1000), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_on_deprecation(client.get(), nullptr, nullptr), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_on_notification(
                  client.get(), "notifications/test", [](const char*, const char*, void*) {}, nullptr),
              MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_on_log(client.get(), record_log, &logs), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_set_protocol(client.get(), "legacy"), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_client_connect(client.get(), "c-client", "1.0"), MCP_WRONG_STATE);
}

TEST(CApiClientTest, AServerThatCannotBeReachedIsATransportError) {
    const CClient client(c_api_test::http_url(closed_port()));
    EXPECT_EQ(mcp_client_connect(client.get(), "c-client", "1.0"), MCP_TRANSPORT_ERROR);
    EXPECT_EQ(mcp_last_error_code(), jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_STRNE(mcp_last_error_message(), "");
}

TEST(CApiClientTest, AProgramThatCannotBeStartedIsASystemError) {
    const CClient client(std::vector<const char*>{"/nonexistent/mcp-server", nullptr});
    EXPECT_EQ(mcp_client_connect(client.get(), "c-client", "1.0"), MCP_SYSTEM_ERROR);
    EXPECT_STRNE(mcp_last_error_message(), "");
}

TEST(CApiClientTest, ConnectingAClosedClientIsATransportError) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    EXPECT_EQ(mcp_client_close(client.get()), MCP_OK);
    EXPECT_EQ(mcp_client_connect(client.get(), "c-client", "1.0"), MCP_TRANSPORT_ERROR);
    EXPECT_EQ(mcp_last_error_code(), jsonrpc::g_CONNECTION_CLOSED);
}

TEST(CApiClientTest, CloseDuringConnectSaysTheClientIsClosed) {
    boost::asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    std::thread serving([&] { io_ctx.run(); });
    const CClient client(c_api_test::http_url(stalling.port()));
    mcp_status status = MCP_OK;
    std::int32_t code = 0;
    std::string message;
    std::thread connecting([&] {
        status = mcp_client_connect(client.get(), "c-client", "1.0");
        code = mcp_last_error_code();
        message = mcp_last_error_message();
    });
    EXPECT_TRUE(eventually([&] { return stalling.accepted() == 1; }));
    EXPECT_EQ(mcp_client_close(client.get()), MCP_OK);
    connecting.join();
    io_ctx.stop();
    serving.join();
    EXPECT_EQ(status, MCP_TRANSPORT_ERROR);
    EXPECT_EQ(code, jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_NE(message.find("The client is closed"), std::string::npos) << message;
    EXPECT_EQ(message.find("legacy"), std::string::npos) << message;
}

TEST(CApiClientTest, AConnectThatFailedCanBeMadeAgain) {
    std::atomic<bool> allowed{false};
    Peer peer(false);
    peer.start([&](mcp::StreamableHttpSessionManager& http) {
        http.set_bearer_token_validator([&](std::string_view) { return allowed.load(); });
    });
    const CClient client(peer.url(), "token");
    EXPECT_EQ(mcp_client_connect(client.get(), "c-client", "1.0"), MCP_TRANSPORT_ERROR);
    allowed = true;
    ASSERT_EQ(mcp_client_connect(client.get(), "c-client", "1.0"), MCP_OK) << mcp_last_error_message();
    EXPECT_EQ(call(client.get(), "plain").status, MCP_OK);
}

TEST(CApiClientTest, TheProtocolSetIsTheOneTheSessionSpeaks) {
    Peer peer(true);
    peer.start();
    // Only a session that began with initialize has ping.
    const CClient legacy(peer.url());
    ASSERT_EQ(mcp_client_set_protocol(legacy.get(), "legacy"), MCP_OK);
    legacy.connect();
    EXPECT_EQ(mcp_client_ping(legacy.get()), MCP_OK) << mcp_last_error_message();

    const CClient older(peer.url());
    ASSERT_EQ(mcp_client_set_protocol(older.get(), "2025-06-18"), MCP_OK);
    older.connect();
    EXPECT_EQ(mcp_client_ping(older.get()), MCP_OK) << mcp_last_error_message();

    const CClient automatic(peer.url());
    ASSERT_EQ(mcp_client_set_protocol(automatic.get(), "legacy"), MCP_OK);
    ASSERT_EQ(mcp_client_set_protocol(automatic.get(), nullptr), MCP_OK);
    automatic.connect();
    EXPECT_EQ(mcp_client_ping(automatic.get()), MCP_REQUEST_ERROR);
    EXPECT_EQ(mcp_last_error_code(), jsonrpc::g_METHOD_NOT_FOUND);
}

TEST(CApiClientTest, AProtocolTheSdkDoesNotKnowIsRefused) {
    const CClient client(c_api_test::http_url(closed_port()));
    EXPECT_EQ(mcp_client_set_protocol(client.get(), "2019-01-01"), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_set_protocol(client.get(), ""), MCP_INVALID_ARGUMENT);
}

TEST(CApiClientTest, AFailedConnectNamesTheProtocolSettingOfThisInterface) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    ASSERT_EQ(mcp_client_set_protocol(client.get(), "2026-07-28"), MCP_OK);
    EXPECT_NE(mcp_client_connect(client.get(), "c-client", "1.0"), MCP_OK);
    const std::string message = mcp_last_error_message();
    EXPECT_NE(message.find("mcp_client_set_protocol()"), std::string::npos) << message;
    EXPECT_EQ(message.find("ClientProtocol"), std::string::npos) << message;
}

TEST(CApiClientTest, ArgumentsNestedDeeperThanTheLimitAreRefused) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    client.connect();
    EXPECT_EQ(call(client.get(), "describe", nested_json(g_max_json_depth + 1).c_str()).status,
              MCP_INVALID_ARGUMENT);
    const std::string deepest = nested_json(g_max_json_depth);
    const Called called = call(client.get(), "describe", deepest.c_str());
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    ASSERT_EQ(called.texts.size(), 2U);
    EXPECT_EQ(json::parse(called.texts[1]), json::parse(deepest));
}

TEST(CApiClientTest, ALogMessageOfAnUnknownLevelIsNotDelivered) {
    const auto log = [](const char* level) {
        return json{{"jsonrpc", "2.0"},
                    {"method", "notifications/message"},
                    {"params", {{"level", level}, {"data", "text"}}}};
    };
    RawPeer peer(std::vector<json>{log("verbose"), log("error")});
    const CClient client(peer.url());
    Guarded<std::vector<std::string>> logs;
    ASSERT_EQ(mcp_client_on_log(client.get(), record_log, &logs), MCP_OK);
    client.connect();
    ASSERT_EQ(call(client.get(), "any").status, MCP_OK) << mcp_last_error_message();
    EXPECT_EQ(logs.get(), std::vector<std::string>{R"(3|(null)|"text")"});
}

TEST(CApiClientTest, AnAnswerTheClientCannotUseIsAnInvalidAnswer) {
    // The SDK's decoders refuse the first with std::invalid_argument, the others with
    // nlohmann::json::exception.
    const std::map<std::string, json> results{
        {"tools/call", json::parse(R"({"content":[{"type":"hologram"}]})")},
        {"tools/list", json::parse(R"({"tools":"none"})")},
    };
    RawPeer peer({}, results);
    const CClient client(peer.url());
    client.connect();
    const Called called = call(client.get(), "any");
    EXPECT_EQ(called.status, MCP_INVALID_ANSWER) << called.message;
    char* text = nullptr;
    EXPECT_EQ(mcp_client_list_tools(client.get(), nullptr, &text), MCP_INVALID_ANSWER)
        << mcp_last_error_message();
    EXPECT_EQ(text, nullptr);

    RawPeer unusable_session({}, {{"initialize", json::parse(R"({"protocolVersion":5})")}});
    const CClient refused(unusable_session.url());
    EXPECT_EQ(mcp_client_connect(refused.get(), "c-client", "1.0"), MCP_INVALID_ANSWER)
        << mcp_last_error_message();
}

TEST(CApiClientTest, ArgumentsThatAreNotJsonObjectsAreRefused) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    client.connect();
    EXPECT_EQ(call(client.get(), "describe", "{not json").status, MCP_INVALID_ARGUMENT);
    EXPECT_EQ(call(client.get(), "describe", "[1]").status, MCP_INVALID_ARGUMENT);
    char* text = nullptr;
    EXPECT_EQ(mcp_client_get_prompt(client.get(), "greet", R"({"name":5})", &text),
              MCP_INVALID_ARGUMENT);
    EXPECT_EQ(text, nullptr);
    EXPECT_NE(std::string(mcp_last_error_message()).find("arguments_json"), std::string::npos)
        << mcp_last_error_message();
}

TEST(CApiClientTest, ARequestPastItsTimeoutIsARequestError) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    ASSERT_EQ(mcp_client_set_request_timeout_ms(client.get(), 500), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "hold");
    EXPECT_EQ(called.status, MCP_REQUEST_ERROR);
    EXPECT_EQ(called.code, jsonrpc::g_REQUEST_TIMEOUT);
}

TEST(CApiClientTest, TheBearerTokenIsSentToTheServer) {
    Peer peer(false);
    peer.start([](mcp::StreamableHttpSessionManager& http) {
        http.set_bearer_token_validator([](std::string_view token) { return token == "right"; });
    });
    const CClient with_token(peer.url(), "right");
    EXPECT_EQ(mcp_client_connect(with_token.get(), "c-client", "1.0"), MCP_OK)
        << mcp_last_error_message();

    const CClient without_token(peer.url());
    EXPECT_EQ(mcp_client_connect(without_token.get(), "c-client", "1.0"), MCP_TRANSPORT_ERROR);
    ASSERT_NE(mcp_last_error_data(), nullptr);
    EXPECT_EQ(json::parse(mcp_last_error_data()).value("httpStatus", 0), 401);
}

TEST(CApiClientTest, PingAnswersInALegacySession) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    client.connect();
    EXPECT_EQ(mcp_client_ping(client.get()), MCP_OK) << mcp_last_error_message();
}

TEST(CApiClientTest, PingIsRefusedInAModernSession) {
    Peer peer(true);
    peer.start();
    const CClient client(peer.url());
    client.connect();
    EXPECT_EQ(mcp_client_ping(client.get()), MCP_REQUEST_ERROR);
    EXPECT_EQ(mcp_last_error_code(), jsonrpc::g_METHOD_NOT_FOUND);
    EXPECT_EQ(mcp_last_error_data(), nullptr);
}

TEST(CApiClientTest, ANotificationReachesTheCallbackOfItsMethod) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    Guarded<std::vector<std::string>> seen;
    ASSERT_EQ(mcp_client_on_notification(
                  client.get(), "notifications/tools/list_changed",
                  [](const char* method, const char* params_json, void* user_data) {
                      static_cast<Guarded<std::vector<std::string>>*>(user_data)->update(
                          [&](std::vector<std::string>& all) {
                              all.push_back(std::string(method) + "|" + params_json);
                          });
                  },
                  &seen),
              MCP_OK);
    client.connect();
    peer.server().sync().notify_tools_list_changed();
    EXPECT_TRUE(eventually([&] { return !seen.get().empty(); }));
    EXPECT_EQ(seen.get(), std::vector<std::string>{"notifications/tools/list_changed|{}"});
}

TEST(CApiClientTest, ANotificationTheClientHandlesItselfIsRefused) {
    const CClient client(c_api_test::http_url(closed_port()));
    const mcp_notification_fn ignore = [](const char*, const char*, void*) {};
    EXPECT_EQ(mcp_client_on_notification(client.get(), "notifications/cancelled", ignore, nullptr),
              MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_on_notification(client.get(), "notifications/message", ignore, nullptr),
              MCP_INVALID_ARGUMENT);
    EXPECT_NE(std::string(mcp_last_error_message()).find("mcp_client_on_log()"), std::string::npos)
        << mcp_last_error_message();
}

TEST(CApiClientTest, DeprecationNoticesGoToTheCallback) {
    Peer peer(false);
    peer.start();
    const CClient client(peer.url());
    Guarded<std::vector<std::string>> notices;
    ASSERT_EQ(mcp_client_on_deprecation(
                  client.get(),
                  [](const char* feature, const char* proposal, const char*, void* user_data) {
                      static_cast<Guarded<std::vector<std::string>>*>(user_data)->update(
                          [&](std::vector<std::string>& seen) {
                              seen.push_back(std::string(feature) + "|" + proposal);
                          });
                  },
                  &notices),
              MCP_OK);
    client.connect();
    ASSERT_EQ(mcp_client_set_log_level(client.get(), MCP_LOG_INFO), MCP_OK);
    EXPECT_EQ(notices.get(), std::vector<std::string>{"Logging|SEP-2577"});
}

TEST(CApiClientTest, AServerProcessIsServedOverItsStandardStreams) {
    const CClient client(std::vector<const char*>{MCP_TEST_STDIO_SERVER, "serve", "extra", nullptr});
    client.connect();

    const Called called = call(client.get(), "args");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(json::parse(called.structured), json({{"args", {"serve", "extra"}}}));

    char* text = nullptr;
    ASSERT_EQ(mcp_client_read_resource(client.get(), "test://greeting", &text), MCP_OK);
    EXPECT_EQ(json::parse(take_text(text))["contents"][0].value("text", ""), "hello");
    ASSERT_EQ(mcp_client_get_prompt(client.get(), "greet", R"({"name":"Ada"})", &text), MCP_OK);
    EXPECT_EQ(json::parse(take_text(text))["messages"][0]["content"].value("text", ""), "Hello, Ada");
}

// The code the SDK gives its own errors for a connection that ended.
TEST(CApiClientTest, AnErrorOfAServerProcessWithTheConnectionClosedCodeIsARequestError) {
    const CClient client(std::vector<const char*>{MCP_TEST_STDIO_SERVER, nullptr});
    client.connect();
    const std::string arguments = json{{"code", jsonrpc::g_CONNECTION_CLOSED}}.dump();
    const Called called = call(client.get(), "refuse", arguments.c_str());
    EXPECT_EQ(called.status, MCP_REQUEST_ERROR);
    EXPECT_EQ(called.code, jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_NE(called.message.find("refused"), std::string::npos) << called.message;
    EXPECT_EQ(called.data, R"({"reason":"asked to"})");
    EXPECT_EQ(call(client.get(), "args").status, MCP_OK) << mcp_last_error_message();
}

TEST(CApiClientTest, AQuestionOfAServerProcessReachesTheCallback) {
    CClient client(std::vector<const char*>{MCP_TEST_STDIO_SERVER, nullptr});
    Answerer answerer = [](mcp_elicitation* request, const std::string&, const std::string&) {
        EXPECT_EQ(mcp_elicitation_accept(request, R"({"v":7})"), MCP_OK);
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask", R"({"question":"Which?"})");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(json::parse(called.structured), json({{"answer", 7}}));
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST(CApiClientTest, ACallbackThatDoesNotAnswerFailsALegacyQuestion) {
    Peer peer(false);
    peer.start();
    CClient client(peer.url());
    Answerer answerer = [](mcp_elicitation*, const std::string&, const std::string&) {};
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_NE(outcome_of(called).value("error", "").find("did not answer"), std::string::npos)
        << called.whole;
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST(CApiClientTest, ACallbackThatDoesNotAnswerFailsAModernCall) {
    Peer peer(true);
    peer.expire_questions_soon();
    peer.start();
    CClient client(peer.url());
    Answerer answerer = [](mcp_elicitation*, const std::string&, const std::string&) {};
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    EXPECT_EQ(called.status, MCP_ERROR);
    EXPECT_NE(called.message.find("did not answer"), std::string::npos) << called.message;
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST(CApiClientTest, DestroyFromACallbackIsRefused) {
    Peer peer(false);
    peer.start();
    CClient client(peer.url());
    Guarded<mcp_status> destroyed;
    Answerer answerer = [&](mcp_elicitation* request, const std::string&, const std::string&) {
        destroyed.set(mcp_client_destroy(client.get()));
        mcp_elicitation_decline(request);
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(outcome_of(called).value("action", ""), "decline");
    EXPECT_EQ(destroyed.get(), MCP_WRONG_THREAD);
    EXPECT_EQ(client.destroy(), MCP_OK);
}

// mcp_client_close() may be called from a callback that still runs while another thread destroys
// the client.
TEST(CApiClientTest, ACallbackMayCloseTheClientWhileItIsDestroyed) {
    Peer peer(false);
    peer.start();
    CClient client(peer.url());
    struct Probe {
        mcp_client* handle = nullptr;
        Signal entered;
        Signal destroying;
        mcp_status closed = MCP_ERROR;
    } probe;
    probe.handle = client.get();
    ASSERT_EQ(mcp_client_on_notification(
                  client.get(), "notifications/tools/list_changed",
                  [](const char*, const char*, void* user_data) {
                      auto& probe = *static_cast<Probe*>(user_data);
                      probe.entered.set();
                      probe.destroying.wait();
                      probe.closed = mcp_client_close(probe.handle);
                  },
                  &probe),
              MCP_OK);
    client.connect();
    mcp_client* const handle = client.release();
    peer.server().sync().notify_tools_list_changed();
    ASSERT_TRUE(probe.entered.wait());

    probe.destroying.set();
    EXPECT_EQ(mcp_client_destroy(handle), MCP_OK);
    EXPECT_EQ(probe.closed, MCP_OK);
}

TEST(CApiClientTest, DestroyWaitsForTheElicitationCallback) {
    Peer peer(false);
    peer.start();
    CClient client(peer.url());
    Signal entered;
    Signal release;
    std::atomic<bool> finished{false};
    Answerer answerer = [&](mcp_elicitation*, const std::string&, const std::string&) {
        entered.set();
        release.wait(g_release_guard);
        finished = true;
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    mcp_client* const handle = client.release();
    Guarded<mcp_status> called;
    std::thread caller([&] { called.set(call(handle, "ask").status); });
    ASSERT_TRUE(entered.wait());

    std::atomic<bool> destroyed{false};
    mcp_status status = MCP_ERROR;
    std::thread destroyer([&] {
        status = mcp_client_destroy(handle);
        destroyed = true;
    });
    // The caller's function returns once destroy closed the client, before destroy frees it.
    caller.join();
    EXPECT_EQ(called.get(), MCP_TRANSPORT_ERROR);
    // Time is the subject: destroy must still be waiting while the callback runs.
    EXPECT_FALSE(eventually([&] { return destroyed.load(); }, std::chrono::milliseconds(200)));
    release.set();
    destroyer.join();
    EXPECT_TRUE(finished.load());
    EXPECT_EQ(status, MCP_OK);
}

TEST_P(CApiClientEraTest, AToolResultGivesItsTextStructuredContentAndJson) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    const Called called = call(client.get(), "describe", R"({"a":1})");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_FALSE(called.is_error);
    ASSERT_EQ(called.texts.size(), 2U);
    EXPECT_EQ(called.texts[0], "first");
    EXPECT_EQ(json::parse(called.texts[1]), json({{"a", 1}}));
    EXPECT_EQ(json::parse(called.structured), json({{"sum", 3}}));
    EXPECT_EQ(called.whole["content"].size(), 2U);
    EXPECT_EQ(called.whole["structuredContent"], json({{"sum", 3}}));
}

TEST_P(CApiClientEraTest, AResultWithoutStructuredContentHasNone) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    const Called called = call(client.get(), "plain");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(called.texts, std::vector<std::string>{"only text"});
    EXPECT_EQ(called.structured, "(null)");
}

TEST_P(CApiClientEraTest, AToolFailureIsAnErrorResult) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    const Called called = call(client.get(), "fail");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_TRUE(called.is_error);
    EXPECT_EQ(called.texts, std::vector<std::string>{"it broke"});
}

TEST_P(CApiClientEraTest, AnUnknownToolIsARequestErrorWithItsCode) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    const Called called = call(client.get(), "missing");
    EXPECT_EQ(called.status, MCP_REQUEST_ERROR);
    EXPECT_EQ(called.code, jsonrpc::g_INVALID_PARAMS);
    EXPECT_NE(called.message.find("missing"), std::string::npos) << called.message;
}

TEST_P(CApiClientEraTest, ListsAreReturnedAsJson) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    char* text = nullptr;
    ASSERT_EQ(mcp_client_list_tools(client.get(), nullptr, &text), MCP_OK) << mcp_last_error_message();
    EXPECT_EQ(values_of(json::parse(take_text(text))["tools"], "name"),
              (std::vector<std::string>{"ask", "describe", "fail", "hold", "log", "plain"}));
    ASSERT_EQ(mcp_client_list_resources(client.get(), nullptr, &text), MCP_OK)
        << mcp_last_error_message();
    EXPECT_EQ(values_of(json::parse(take_text(text))["resources"], "uri"),
              std::vector<std::string>{"test://greeting"});
    ASSERT_EQ(mcp_client_list_prompts(client.get(), nullptr, &text), MCP_OK)
        << mcp_last_error_message();
    EXPECT_EQ(values_of(json::parse(take_text(text))["prompts"], "name"),
              std::vector<std::string>{"greet"});
}

TEST_P(CApiClientEraTest, AResourceAndAPromptAreReturnedAsJson) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    char* text = nullptr;
    ASSERT_EQ(mcp_client_read_resource(client.get(), "test://greeting", &text), MCP_OK)
        << mcp_last_error_message();
    const json read = json::parse(take_text(text));
    EXPECT_EQ(read["contents"][0].value("text", ""), "hello");
    EXPECT_EQ(read["contents"][0].value("uri", ""), "test://greeting");
    ASSERT_EQ(mcp_client_get_prompt(client.get(), "greet", R"({"name":"Ada"})", &text), MCP_OK)
        << mcp_last_error_message();
    const json prompt = json::parse(take_text(text));
    EXPECT_EQ(prompt["messages"][0].value("role", ""), "user");
    EXPECT_EQ(prompt["messages"][0]["content"].value("text", ""), "Hello, Ada");
    EXPECT_EQ(mcp_client_get_prompt(client.get(), "greet", nullptr, &text), MCP_REQUEST_ERROR);
    EXPECT_EQ(mcp_last_error_code(), jsonrpc::g_INVALID_PARAMS);
    EXPECT_EQ(text, nullptr);
}

TEST_P(CApiClientEraTest, CallsOnAClosedClientAreTransportErrors) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    ASSERT_EQ(mcp_client_close(client.get()), MCP_OK);
    const Called called = call(client.get(), "describe");
    EXPECT_EQ(called.status, MCP_TRANSPORT_ERROR);
    EXPECT_EQ(called.code, jsonrpc::g_CONNECTION_CLOSED);
}

TEST_P(CApiClientEraTest, CloseFromAnotherThreadEndsACallThatWaits) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    Guarded<Called> called;
    std::thread caller([&] { called.set(call(client.get(), "hold")); });
    ASSERT_TRUE(peer.controls().holding.wait());
    EXPECT_EQ(mcp_client_close(client.get()), MCP_OK);
    caller.join();
    EXPECT_EQ(called.get().status, MCP_TRANSPORT_ERROR);
    EXPECT_EQ(called.get().code, jsonrpc::g_CONNECTION_CLOSED);
}

TEST_P(CApiClientEraTest, LogMessagesReachTheCallbackBeforeTheResult) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    Guarded<std::vector<std::string>> logs;
    ASSERT_EQ(mcp_client_on_log(client.get(), record_log, &logs), MCP_OK);
    client.connect();
    ASSERT_EQ(mcp_client_set_log_level(client.get(), MCP_LOG_DEBUG), MCP_OK)
        << mcp_last_error_message();
    ASSERT_EQ(call(client.get(), "log").status, MCP_OK);
    // Read without waiting: the messages were delivered before the call returned.
    EXPECT_EQ(logs.get(), (std::vector<std::string>{R"(6|worker|"quiet")", R"(3|(null)|"loud")"}));
}

TEST_P(CApiClientEraTest, OnlyLogMessagesOfTheLevelSetArrive) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    Guarded<std::vector<std::string>> logs;
    ASSERT_EQ(mcp_client_on_log(client.get(), record_log, &logs), MCP_OK);
    client.connect();
    ASSERT_EQ(mcp_client_set_log_level(client.get(), MCP_LOG_ERROR), MCP_OK)
        << mcp_last_error_message();
    ASSERT_EQ(call(client.get(), "log").status, MCP_OK);
    EXPECT_EQ(logs.get(), std::vector<std::string>{R"(3|(null)|"loud")"});
}

TEST_P(CApiClientEraTest, CallsThatWaitForTheEventLoopAreRefusedOnIt) {
    struct Probe {
        mcp_client* client = nullptr;
        Guarded<std::vector<mcp_status>> statuses;
    };
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    Probe probe;
    probe.client = client.get();
    ASSERT_EQ(mcp_client_on_log(
                  client.get(),
                  [](mcp_log_level, const char*, const char*, void* user_data) {
                      auto* seen = static_cast<Probe*>(user_data);
                      char* text = nullptr;
                      seen->statuses.set({mcp_client_list_tools(seen->client, nullptr, &text),
                                          mcp_client_destroy(seen->client)});
                  },
                  &probe),
              MCP_OK);
    client.connect();
    ASSERT_EQ(mcp_client_set_log_level(client.get(), MCP_LOG_DEBUG), MCP_OK);
    ASSERT_EQ(call(client.get(), "log").status, MCP_OK);
    EXPECT_EQ(probe.statuses.get(), std::vector<mcp_status>(2, MCP_WRONG_THREAD));
}

TEST_P(CApiClientEraTest, AnAcceptedFormAnswersTheServer) {
    Peer peer(modern());
    peer.start();
    CClient client(peer.url());
    Guarded<std::vector<std::string>> asked;
    Answerer answerer = [&](mcp_elicitation* request, const std::string& message,
                            const std::string& schema) {
        asked.set({message, schema});
        EXPECT_EQ(mcp_elicitation_accept(request, R"({"name":"Ada"})"), MCP_OK);
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(outcome_of(called), json({{"action", "accept"}, {"content", {{"name", "Ada"}}}}));
    const auto question = asked.get();
    ASSERT_EQ(question.size(), 2U);
    EXPECT_EQ(question[0], "Who are you?");
    EXPECT_EQ(json::parse(question[1]), json::parse(c_api_test::g_name_form));
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST_P(CApiClientEraTest, ADeclinedFormAnswersTheServer) {
    Peer peer(modern());
    peer.start();
    CClient client(peer.url());
    Answerer answerer = [](mcp_elicitation* request, const std::string&, const std::string&) {
        EXPECT_EQ(mcp_elicitation_decline(request), MCP_OK);
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(outcome_of(called), json({{"action", "decline"}, {"content", nullptr}}));
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST_P(CApiClientEraTest, ACancelledFormAnswersTheServer) {
    Peer peer(modern());
    peer.start();
    CClient client(peer.url());
    Answerer answerer = [](mcp_elicitation* request, const std::string&, const std::string&) {
        EXPECT_EQ(mcp_elicitation_cancel(request), MCP_OK);
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(outcome_of(called), json({{"action", "cancel"}, {"content", nullptr}}));
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST_P(CApiClientEraTest, AcceptRefusesContentThatDoesNotMatchAndAnswersNothing) {
    Peer peer(modern());
    peer.start();
    CClient client(peer.url());
    Guarded<std::vector<mcp_status>> statuses;
    Guarded<std::string> mismatch;
    Answerer answerer = [&](mcp_elicitation* request, const std::string&, const std::string&) {
        const mcp_status refused = mcp_elicitation_accept(request, R"({"name":5})");
        mismatch.set(mcp_last_error_message());
        statuses.set({refused, mcp_elicitation_accept(request, "[1]"),
                      mcp_elicitation_accept(request, R"({"name":"Ada"})")});
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(statuses.get(),
              (std::vector<mcp_status>{MCP_INVALID_ANSWER, MCP_INVALID_ARGUMENT, MCP_OK}));
    EXPECT_NE(mismatch.get().find("name"), std::string::npos) << mismatch.get();
    EXPECT_EQ(outcome_of(called), json({{"action", "accept"}, {"content", {{"name", "Ada"}}}}));
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST_P(CApiClientEraTest, ASecondAnswerIsRefused) {
    Peer peer(modern());
    peer.start();
    CClient client(peer.url());
    Guarded<mcp_status> second;
    Answerer answerer = [&](mcp_elicitation* request, const std::string&, const std::string&) {
        EXPECT_EQ(mcp_elicitation_decline(request), MCP_OK);
        second.set(mcp_elicitation_accept(request, R"({"name":"Ada"})"));
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(second.get(), MCP_WRONG_STATE);
    EXPECT_EQ(outcome_of(called).value("action", ""), "decline");
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST_P(CApiClientEraTest, TheElicitationCallbackMayCallItsClient) {
    Peer peer(modern());
    peer.start();
    CClient client(peer.url());
    Guarded<std::string> listed;
    Answerer answerer = [&](mcp_elicitation* request, const std::string&, const std::string&) {
        char* text = nullptr;
        if (mcp_client_list_prompts(client.get(), nullptr, &text) == MCP_OK) {
            listed.set(json::parse(take_text(text))["prompts"][0].value("name", ""));
        } else {
            listed.set(mcp_last_error_message());
        }
        mcp_elicitation_decline(request);
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    const Called called = call(client.get(), "ask");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    EXPECT_EQ(listed.get(), "greet");
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST_P(CApiClientEraTest, CallsFromSeveralThreadsAreEachAnswered) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    std::atomic<int> answered{0};
    std::vector<std::thread> callers;
    for (int caller = 0; caller < 4; ++caller) {
        callers.emplace_back([&, caller] {
            for (int round = 0; round < 10; ++round) {
                const json arguments{{"caller", caller}, {"round", round}};
                const Called called = call(client.get(), "describe", arguments.dump().c_str());
                if (called.status == MCP_OK && called.texts.size() == 2 &&
                    json::parse(called.texts[1]) == arguments) {
                    ++answered;
                }
            }
        });
    }
    for (auto& thread : callers) {
        thread.join();
    }
    EXPECT_EQ(answered.load(), 40);
}

TEST_P(CApiClientEraTest, CloseWhileCallsAreMadeEndsEachWithATransportError) {
    Peer peer(modern());
    peer.start();
    const CClient client(peer.url());
    client.connect();
    std::atomic<int> answered{0};
    Guarded<std::vector<mcp_status>> ended;
    std::vector<std::thread> callers;
    for (int caller = 0; caller < 3; ++caller) {
        callers.emplace_back([&] {
            for (;;) {
                const mcp_status status = call(client.get(), "plain").status;
                if (status != MCP_OK) {
                    ended.update([&](std::vector<mcp_status>& all) { all.push_back(status); });
                    return;
                }
                ++answered;
            }
        });
    }
    EXPECT_TRUE(eventually([&] { return answered.load() >= 20; }));
    EXPECT_EQ(mcp_client_close(client.get()), MCP_OK);
    for (auto& thread : callers) {
        thread.join();
    }
    EXPECT_EQ(ended.get(), std::vector<mcp_status>(3, MCP_TRANSPORT_ERROR));
}

TEST_P(CApiClientEraTest, QuestionsAreGivenToTheCallbackOneAtATime) {
    Peer peer(modern());
    peer.start();
    CClient client(peer.url());
    Signal first_entered;
    Signal release;
    std::atomic<int> entered{0};
    Answerer answerer = [&](mcp_elicitation* request, const std::string&, const std::string&) {
        if (++entered == 1) {
            first_entered.set();
            release.wait(g_release_guard);
        }
        mcp_elicitation_decline(request);
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    std::thread first([&] { static_cast<void>(call(client.get(), "ask")); });
    EXPECT_TRUE(first_entered.wait());
    std::thread second([&] { static_cast<void>(call(client.get(), "ask")); });
    // Time is the subject: the second question must wait while the callback answers the first.
    EXPECT_FALSE(eventually([&] { return entered.load() > 1; }, std::chrono::milliseconds(100)));
    release.set();
    first.join();
    second.join();
    EXPECT_EQ(entered.load(), 2);
    EXPECT_EQ(client.destroy(), MCP_OK);
}

TEST_P(CApiClientEraTest, CloseEndsACallThatWaitsForTheElicitationCallback) {
    Peer peer(modern());
    peer.expire_questions_soon();
    peer.start();
    CClient client(peer.url());
    Signal entered;
    Signal release;
    Answerer answerer = [&](mcp_elicitation*, const std::string&, const std::string&) {
        entered.set();
        release.wait(g_release_guard);
    };
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), run_answerer, &answerer), MCP_OK);
    client.connect();
    Guarded<Called> called;
    Signal returned;
    std::thread caller([&] {
        called.set(call(client.get(), "ask"));
        returned.set();
    });
    ASSERT_TRUE(entered.wait());
    EXPECT_EQ(mcp_client_close(client.get()), MCP_OK);
    // The callback still runs: the call must not wait for it.
    EXPECT_TRUE(returned.wait()) << "the call waited for the elicitation callback";
    release.set();
    caller.join();
    EXPECT_EQ(called.get().status, MCP_TRANSPORT_ERROR);
    EXPECT_EQ(called.get().code, jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_EQ(client.destroy(), MCP_OK);
}

INSTANTIATE_TEST_SUITE_P(Eras, CApiClientEraTest, ::testing::Bool(), c_api_test::era_name);

namespace {

void answer_ada(mcp_elicitation* request, const char*, const char*, void*) {
    mcp_elicitation_accept(request, R"({"name":"Ada"})");
}

}  // namespace

TEST(CApiPairTest, ACClientAndACServerTalkOverHttp) {
    c_api_test::CServer server;
    Guarded<c_api_test::Asked> asked;
    server.add_tool("greet", [&](mcp_ctx* ctx, const std::string&) {
        const c_api_test::Asked got = c_api_test::ask(ctx);
        asked.set(got);
        mcp_ctx_log(ctx, MCP_LOG_INFO, "greeter", "asked");
        mcp_ctx_add_text(ctx, got.content.c_str());
    });
    server.start();

    CClient client(server.url());
    Guarded<std::vector<std::string>> logs;
    ASSERT_EQ(mcp_client_on_log(client.get(), record_log, &logs), MCP_OK);
    ASSERT_EQ(mcp_client_on_elicitation(client.get(), answer_ada, nullptr), MCP_OK);
    client.connect();
    ASSERT_EQ(mcp_client_set_log_level(client.get(), MCP_LOG_INFO), MCP_OK) << mcp_last_error_message();
    const Called called = call(client.get(), "greet");
    ASSERT_EQ(called.status, MCP_OK) << called.message;
    ASSERT_EQ(called.texts.size(), 1U);
    EXPECT_EQ(json::parse(called.texts[0]), json({{"name", "Ada"}}));
    EXPECT_EQ(asked.get().status, MCP_OK) << asked.get().message;
    EXPECT_EQ(logs.get(), std::vector<std::string>{R"(6|greeter|"asked")"});
    EXPECT_EQ(client.destroy(), MCP_OK);
}

}  // namespace c_api_client_test
