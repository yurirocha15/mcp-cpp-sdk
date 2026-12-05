#include "mcp/auth/oauth.hpp"
#include "mcp/client/client.hpp"
#include "mcp/core/async.hpp"
#include "mcp/core/constants.hpp"
#include "mcp/server/server.hpp"
#include "mcp/transport/http_client.hpp"
#include "mcp/transport/http_session_manager.hpp"

#include <gtest/gtest.h>

#include "support/hang_guard.hpp"

#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/system/system_error.hpp>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef MCP_TEST_STDIO_SERVER
#error "MCP_TEST_STDIO_SERVER must name the stdio test server executable"
#endif

namespace client_endpoint_test {

using nlohmann::json;

class FixedTokenAuthenticator final : public mcp::auth::Authenticator {
   public:
    [[nodiscard]] std::string get_access_token() const override { return "token"; }
    mcp::Task<bool> try_refresh_token() override { co_return false; }
};

mcp::StdioProcessOptions test_server(std::vector<std::string> arguments = {"serve"}) {
    mcp::StdioProcessOptions process;
    process.command = MCP_TEST_STDIO_SERVER;
    process.arguments = std::move(arguments);
    process.stderr_mode = mcp::StderrMode::eDiscard;
    return process;
}

TEST(ClientEndpointTest, RefusesAnEmptyCommandOrFactory) {
    EXPECT_THROW(static_cast<void>(mcp::Endpoint::stdio(std::vector<std::string>{})),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(mcp::Endpoint::stdio(mcp::StdioProcessOptions{})),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(mcp::Endpoint::stdio({})), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(mcp::Endpoint::stdio(std::vector<std::string>{"", "serve"})),
                 std::invalid_argument);
    const mcp::StdioRestartPolicy restart{.max_restarts = 1};
    EXPECT_THROW(static_cast<void>(mcp::Endpoint::stdio(std::vector<std::string>{}, restart)),
                 std::invalid_argument);
    EXPECT_THROW(
        static_cast<void>(mcp::Endpoint::stdio(std::vector<std::string>{"", "serve"}, restart)),
        std::invalid_argument);
    EXPECT_THROW(static_cast<void>(mcp::Endpoint::stdio({}, restart)), std::invalid_argument);
    EXPECT_THROW(static_cast<void>(mcp::Endpoint::stdio(mcp::StdioProcessOptions{}, restart)),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(mcp::Endpoint::custom({})), std::invalid_argument);
    const auto null_transport = mcp::Endpoint::custom(
        [](const mcp::Executor&) -> std::shared_ptr<mcp::ITransport> { return nullptr; });
    EXPECT_THROW(mcp::Client client(null_transport), std::invalid_argument);
}

// The options are checked before the endpoint makes its transport, which may start a process.
TEST(ClientEndpointTest, OptionsAreCheckedBeforeTheTransportIsMade) {
    bool made = false;
    const auto endpoint =
        mcp::Endpoint::custom([&made](const mcp::Executor&) -> std::shared_ptr<mcp::ITransport> {
            made = true;
            return nullptr;
        });
    mcp::ClientOptions options;
    options.request_timeout = std::chrono::milliseconds(0);
    EXPECT_THROW(mcp::Client client(endpoint, options), std::invalid_argument);
    EXPECT_FALSE(made);
}

TEST(ClientEndpointTest, LaunchesTheServerAndCallsATool) {
    mcp::Client client(mcp::Endpoint::stdio(test_server({"serve", "first-argument"})));
    const auto result = boost::asio::co_spawn(
                            client.executor().get(),
                            [&client]() -> mcp::Task<mcp::CallToolResult> {
                                co_await client.connect("endpoint-test", "1.0");
                                co_return co_await client.call_tool("args", json::object());
                            },
                            boost::asio::use_future)
                            .get();
    ASSERT_FALSE(result.isError.value_or(false));
    ASSERT_TRUE(result.structuredContent.has_value());
    const auto arguments = result.structuredContent->dump();
    EXPECT_NE(arguments.find("first-argument"), std::string::npos) << arguments;
}

TEST(ClientEndpointTest, CommandVectorNamesTheProgramAndItsArguments) {
    mcp::Client client(
        mcp::Endpoint::stdio(std::vector<std::string>{MCP_TEST_STDIO_SERVER, "serve", "second"}));
    const auto result = boost::asio::co_spawn(
                            client.executor().get(),
                            [&client]() -> mcp::Task<mcp::CallToolResult> {
                                co_await client.connect("endpoint-test", "1.0");
                                co_return co_await client.call_tool("args", json::object());
                            },
                            boost::asio::use_future)
                            .get();
    ASSERT_TRUE(result.structuredContent.has_value());
    EXPECT_NE(result.structuredContent->dump().find("second"), std::string::npos);
}

// A command written in braces is the program and its arguments, also when it is the program alone.
TEST(ClientEndpointTest, BracedCommandNamesTheProgramAndItsArguments) {
    const std::vector<std::pair<mcp::Endpoint, json>> cases = {
        {mcp::Endpoint::stdio({MCP_TEST_STDIO_SERVER}), json::array()},
        {mcp::Endpoint::stdio({MCP_TEST_STDIO_SERVER, "serve", "third"}), json{"serve", "third"}}};
    for (const auto& [endpoint, arguments] : cases) {
        mcp::Client client(endpoint);
        client.sync().connect("endpoint-test", "1.0");
        const auto result = client.sync().call_tool("args", json::object());
        ASSERT_TRUE(result.structuredContent.has_value());
        EXPECT_EQ(result.structuredContent->at("args"), arguments);
    }
}

/// The code a blocking call failed with, or 0 when it succeeded.
template <typename Call>
int failure_code(Call call) {
    try {
        call();
    } catch (const mcp::McpError& error) {
        return error.code();
    }
    return 0;
}

json crash(int status) { return json{{"status", status}}; }

// A server that ends on its own is started again, and the same Client, handlers and blocking view
// go on with it; a legacy session initializes the new process first.
TEST(ClientEndpointTest, ARestartedServerServesTheSameClient) {
    for (const bool legacy : {false, true}) {
        SCOPED_TRACE(legacy ? "legacy session" : "modern session");
        mcp::ClientOptions options;
        if (legacy) {
            options.protocol = mcp::ClientProtocol::legacy();
        }
        std::atomic<int> ended_alone{0};
        auto process = test_server({"serve", "restarted"});
        process.on_exit = [&](const mcp::ProcessExit& exit) {
            if (!exit.requested) {
                ++ended_alone;
            }
        };
        mcp::Client client(
            mcp::Endpoint::stdio(process, {.max_restarts = 2, .delay = std::chrono::milliseconds(50)}),
            options);
        const auto connected = client.sync().connect("endpoint-test", "1.0");
        EXPECT_EQ(connected.era, legacy ? mcp::ProtocolEra::eLegacy : mcp::ProtocolEra::eModern);

        EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
                  mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
        // Made while the server starts again, this call waits for it.
        const auto result = client.sync().call_tool("args", json::object());
        ASSERT_TRUE(result.structuredContent.has_value());
        EXPECT_EQ(result.structuredContent->at("args"), (json{"serve", "restarted"}));
        EXPECT_EQ(ended_alone.load(), 1);

        EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(4)); }),
                  mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
        EXPECT_FALSE(client.sync().list_tools().tools.empty());
    }
}

/// Waits on the client's loop until @p flag is set.
mcp::Task<void> wait_for(const std::atomic<bool>& flag) {
    while (!flag.load()) {
        boost::asio::steady_timer timer(co_await boost::asio::this_coro::executor,
                                        std::chrono::milliseconds(10));
        co_await timer.async_wait(boost::asio::use_awaitable);
    }
}

// A restarted server numbers its requests from the start again. The answer to a question of the
// ended process is not taken as the answer to the new process's question of the same id.
TEST(ClientEndpointTest, AnAnswerForAnEndedServerDoesNotReachTheRestartedOne) {
    mcp::ClientOptions options;
    options.protocol = mcp::ClientProtocol::legacy();
    mcp::Client client(mcp::Endpoint::stdio(
                           test_server(), {.max_restarts = 1, .delay = std::chrono::milliseconds(50)}),
                       options);
    std::atomic<bool> second_asked{false};
    std::atomic<bool> first_answered{false};
    client.on_elicitation([&](const mcp::ElicitRequestParams& params) -> mcp::Task<mcp::ElicitResult> {
        const bool first =
            std::get<mcp::ElicitRequestFormParams>(params).message == "the first question";
        if (first) {
            // Answered once the restarted server has asked its own question.
            co_await wait_for(second_asked);
        } else {
            second_asked = true;
            co_await wait_for(first_answered);
        }
        mcp::ElicitResult result;
        result.action = mcp::ElicitAction::eAccept;
        result.content = json{{"v", first ? "the first answer" : "the second answer"}};
        if (first) {
            first_answered = true;
        }
        co_return result;
    });
    client.sync().connect("endpoint-test", "1.0");
    EXPECT_EQ(failure_code([&] {
                  client.sync().call_tool(
                      "ask", json{{"question", "the first question"}, {"crash_after_ms", 100}});
              }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    const auto result = client.sync().call_tool("ask", json{{"question", "the second question"}});
    ASSERT_TRUE(result.structuredContent.has_value());
    EXPECT_EQ(result.structuredContent->at("answer"), "the second answer");
}

// Past the last start the policy allows, the client closes as it does without one.
TEST(ClientEndpointTest, TheClientClosesWhenThePolicyAllowsNoMoreStarts) {
    mcp::Client client(mcp::Endpoint::stdio(
        test_server(), {.max_restarts = 1, .delay = std::chrono::milliseconds(10)}));
    client.sync().connect("endpoint-test", "1.0");
    EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_EQ(failure_code([&] { client.sync().list_tools(); }), 0);
    EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_EQ(failure_code([&] { client.sync().list_tools(); }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
}

// A start that fails uses one of the restarts the policy allows. A restarted server that refuses a
// legacy session's initialize is ended, and the next start, when the policy allows one, serves the
// client; when it allows none, the client closes.
TEST(ClientEndpointTest, AStartThatCannotInitializeUsesARestart) {
    for (const std::size_t max_restarts : {std::size_t{2}, std::size_t{1}}) {
        SCOPED_TRACE(max_restarts);
        const auto counter =
            std::filesystem::temp_directory_path() /
            ("mcp-sdk-starts-" + std::to_string(max_restarts) + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        mcp::ClientOptions options;
        options.protocol = mcp::ClientProtocol::legacy();
        int starts = 0;
        {
            mcp::Client client(
                mcp::Endpoint::stdio(
                    test_server({"refuse-second-initialize", counter.string()}),
                    {.max_restarts = max_restarts, .delay = std::chrono::milliseconds(10)}),
                options);
            client.sync().connect("endpoint-test", "1.0");
            EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
                      mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
            EXPECT_EQ(failure_code([&] { static_cast<void>(client.sync().list_tools()); }),
                      max_restarts == 2 ? 0 : mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
        }
        {
            std::ifstream in(counter);
            in >> starts;
        }
        std::error_code ignored;
        std::filesystem::remove(counter, ignored);
        EXPECT_EQ(starts, static_cast<int>(max_restarts) + 1);
    }
}

// A server that exits with status 0 is shutting down by choice, unless the policy says otherwise.
TEST(ClientEndpointTest, ACleanExitRestartsOnlyWhenThePolicySaysSo) {
    for (const bool after_clean_exit : {false, true}) {
        SCOPED_TRACE(after_clean_exit ? "restart_after_clean_exit" : "default policy");
        mcp::StdioRestartPolicy policy{.max_restarts = 1, .delay = std::chrono::milliseconds(10)};
        policy.restart_after_clean_exit = after_clean_exit;
        mcp::Client client(mcp::Endpoint::stdio(test_server(), policy));
        client.sync().connect("endpoint-test", "1.0");
        EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(0)); }),
                  mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
        EXPECT_EQ(failure_code([&] { client.sync().list_tools(); }),
                  after_clean_exit ? 0 : mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    }
}

// A request made from on_exit, before the client has read the end of the process, waits for the
// restarted server as any request made while it starts again does.
TEST(ClientEndpointTest, ARequestMadeWhenTheServerExitsGoesToTheRestartedOne) {
    std::promise<int> outcome;
    std::atomic<bool> asked{false};
    mcp::Client* asking = nullptr;
    auto process = test_server();
    process.on_exit = [&](const mcp::ProcessExit&) {
        if (asked.exchange(true)) {
            return;
        }
        boost::asio::co_spawn(
            asking->executor().get(),
            [&]() -> mcp::Task<void> {
                try {
                    static_cast<void>(co_await asking->list_tools());
                    outcome.set_value(0);
                } catch (const mcp::McpError& error) {
                    outcome.set_value(error.code());
                } catch (...) {
                    outcome.set_value(-1);
                }
            },
            boost::asio::detached);
    };
    mcp::Client client(
        mcp::Endpoint::stdio(process, {.max_restarts = 1, .delay = std::chrono::milliseconds(10)}));
    asking = &client;
    client.sync().connect("endpoint-test", "1.0");
    EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    auto answered = outcome.get_future();
    ASSERT_EQ(answered.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(answered.get(), 0);
}

// The client stops reading while it answers more of the server's requests than
// ClientOptions::max_incoming_request_bytes allows. An answer it writes once the process has exited
// does not wait for the restart, which only the read side starts.
TEST(ClientEndpointTest, AnAnswerWrittenAfterTheServerExitedLetsTheRestartBegin) {
    mcp::ClientOptions options;
    options.protocol = mcp::ClientProtocol::legacy();
    options.max_incoming_request_bytes = 1;
    options.request_timeout = std::chrono::seconds(5);
    std::atomic<bool> exited{false};
    auto process = test_server();
    process.on_exit = [&exited](const mcp::ProcessExit&) { exited = true; };
    mcp::Client client(
        mcp::Endpoint::stdio(process, {.max_restarts = 1, .delay = std::chrono::milliseconds(10)}),
        options);
    client.on_elicitation([&exited](const mcp::ElicitRequestParams&) -> mcp::Task<mcp::ElicitResult> {
        co_await wait_for(exited);
        mcp::ElicitResult result;
        result.action = mcp::ElicitAction::eAccept;
        result.content = json{{"v", "late"}};
        co_return result;
    });
    client.sync().connect("endpoint-test", "1.0");
    EXPECT_EQ(failure_code([&] {
                  client.sync().call_tool("ask", json{{"question", "q"}, {"crash_after_ms", 100}});
              }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_EQ(failure_code([&] { static_cast<void>(client.sync().list_tools()); }), 0);
}

// stdio.mdx: "Active subscriptions/listen streams must also be re-established after restart.""
// The open listen request goes to the new process again, and the same subscription goes on.
TEST(ClientEndpointTest, AListenStreamGoesOnWithTheRestartedServer) {
    mcp::Client client(mcp::Endpoint::stdio(
        test_server(), {.max_restarts = 1, .delay = std::chrono::milliseconds(10)}));
    client.sync().connect("endpoint-test", "1.0");
    mcp::SubscriptionFilter filter;
    filter.toolsListChanged = true;
    auto subscription = client.sync().listen(filter);
    EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    // The listen request reached the new process before this call did.
    client.sync().call_tool("notify_tools_changed", json::object());
    const auto event = subscription.sync().next();
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->method, "notifications/tools/list_changed");
    EXPECT_FALSE(subscription.end_reason().has_value());
}

// A listen stream the server ended, or the client closed, is not opened again on the restarted
// server; one still open is.
TEST(ClientEndpointTest, OnlyOpenListenStreamsGoOnWithTheRestartedServer) {
    mcp::Client client(mcp::Endpoint::stdio(
        test_server(), {.max_restarts = 1, .delay = std::chrono::milliseconds(10)}));
    client.sync().connect("endpoint-test", "1.0");
    const auto open_streams = [&client] {
        const auto result = client.sync().call_tool("subscription_count", json::object());
        return result.structuredContent.value_or(json::object()).value("count", -1);
    };
    mcp::SubscriptionFilter filter;
    filter.toolsListChanged = true;

    auto ended_by_server = client.sync().listen(filter);
    client.sync().call_tool("close_subscriptions", json::object());
    EXPECT_FALSE(ended_by_server.sync().next().has_value());
    EXPECT_EQ(ended_by_server.end_reason(), mcp::SubscriptionEnd::eServerClosed);

    auto closed_by_client = client.sync().listen(filter);
    closed_by_client.sync().close();
    auto kept_open = client.sync().listen(filter);
    // The server forgets the closed stream once it reads the cancellation.
    eventually([&] { return open_streams() == 1; }, std::chrono::seconds(10),
               std::chrono::milliseconds(10));
    ASSERT_EQ(open_streams(), 1);

    EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_EQ(open_streams(), 1);
    EXPECT_FALSE(kept_open.end_reason().has_value());
}

/// The text of the request @p id of @p method.
std::string request_text(int id, const std::string& method, const json& params) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}.dump();
}

/// Reads from @p transport until the answer to @p id, keeping the id of each answer read.
mcp::Task<void> read_until_answer(mcp::ITransport& transport, int id, std::vector<json>& answered) {
    while (true) {
        const auto text = co_await transport.read_message();
        const auto message = json::parse(text);
        if (message.contains("method") || !message.contains("id")) {
            continue;
        }
        answered.push_back(message.at("id"));
        if (message.at("id") == id) {
            co_return;
        }
    }
}

// A request the transport refuses to write, such as one that holds a newline, is not sent to the
// restarted server either.
TEST(ClientEndpointTest, ARefusedListenRequestIsNotSentToTheRestartedServer) {
    boost::asio::io_context io;
    const auto transport =
        mcp::Endpoint::stdio(test_server(), {.max_restarts = 1, .delay = std::chrono::milliseconds(10)})
            .make_transport(io.get_executor());
    const auto initialize = request_text(
        1, "initialize",
        json{{"protocolVersion", std::string(mcp::constants::protocol::g_PROTOCOL_VERSION_2025_06_18)},
             {"capabilities", json::object()},
             {"clientInfo", {{"name", "endpoint-test"}, {"version", "1.0"}}}});
    const auto initialized = json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}.dump();
    const std::string listen =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\n\"method\":\"subscriptions/listen\","
        "\"params\":{\"notifications\":{}}}";
    const auto crash_call =
        request_text(3, "tools/call", json{{"name", "crash"}, {"arguments", crash(3)}});
    const auto list = request_text(4, "tools/list", json::object());
    std::vector<json> answered;
    bool refused = false;
    auto done = boost::asio::co_spawn(
        io,
        [&]() -> mcp::Task<void> {
            co_await transport->write_message(initialize);
            co_await read_until_answer(*transport, 1, answered);
            co_await transport->write_message(initialized);
            try {
                co_await transport->write_message(listen);
            } catch (const std::invalid_argument&) {
                refused = true;
            }
            co_await transport->write_message(crash_call);
            co_await read_until_answer(*transport, 3, answered);
            // The read side starts the next process, so this write waits while it reads.
            boost::asio::co_spawn(io, transport->write_message(list), boost::asio::detached);
            co_await read_until_answer(*transport, 4, answered);
            transport->close();
        },
        boost::asio::use_future);
    io.run();
    done.get();
    EXPECT_TRUE(refused);
    EXPECT_EQ(answered, (std::vector<json>{1, 3, 4}));
}

// Restarts are opt-in: without a policy, or with one that allows no restarts, a server that fails
// closes the client.
TEST(ClientEndpointTest, AServerThatFailsIsNotRestartedWithoutAPolicy) {
    const std::vector<mcp::Endpoint> endpoints = {
        mcp::Endpoint::stdio(test_server()),
        mcp::Endpoint::stdio(test_server(), {.delay = std::chrono::milliseconds(10)})};
    for (const auto& endpoint : endpoints) {
        mcp::Client client(endpoint);
        client.sync().connect("endpoint-test", "1.0");
        EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
                  mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
        EXPECT_EQ(failure_code([&] { static_cast<void>(client.sync().list_tools()); }),
                  mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    }
    EXPECT_EQ(mcp::StdioRestartPolicy{}.max_restarts, 0U);
}

// A command given as a list starts again as the same program with the same arguments.
TEST(ClientEndpointTest, ARestartedCommandKeepsItsArguments) {
    const mcp::StdioRestartPolicy policy{.max_restarts = 1, .delay = std::chrono::milliseconds(10)};
    const std::vector<mcp::Endpoint> endpoints = {
        mcp::Endpoint::stdio(std::vector<std::string>{MCP_TEST_STDIO_SERVER, "serve", "again"}, policy),
        mcp::Endpoint::stdio({MCP_TEST_STDIO_SERVER, "serve", "again"}, policy)};
    for (const auto& endpoint : endpoints) {
        mcp::Client client(endpoint);
        client.sync().connect("endpoint-test", "1.0");
        EXPECT_EQ(failure_code([&] { client.sync().call_tool("crash", crash(3)); }),
                  mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
        const auto result = client.sync().call_tool("args", json::object());
        ASSERT_TRUE(result.structuredContent.has_value());
        EXPECT_EQ(result.structuredContent->at("args"), (json{"serve", "again"}));
    }
}

// A subscription and a task handle may outlive their client: their blocking calls then fail as a
// closed connection does, and destroying them afterwards is safe.
TEST(ClientEndpointTest, HandlesThatOutliveTheClientRefuseBlockingCalls) {
    std::optional<mcp::Subscription> subscription;
    std::optional<mcp::TaskHandle> handle;
    {
        mcp::Client client(mcp::Endpoint::stdio(test_server()));
        client.sync().connect("endpoint-test", "1.0");
        mcp::SubscriptionFilter filter;
        filter.toolsListChanged = true;
        subscription = client.sync().listen(filter);
        handle = client.task_handle("task-of-a-closed-client");
    }
    EXPECT_EQ(failure_code([&] { static_cast<void>(subscription->sync().next()); }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    EXPECT_EQ(failure_code([&] { static_cast<void>(handle->sync().get()); }),
              mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    subscription.reset();
    handle.reset();
}

TEST(ClientEndpointTest, HttpEndpointConfiguresTheTransportAndMakesTheAuthenticator) {
    bool configured = false;
    bool executor_given = false;
    mcp::HttpEndpointOptions options;
    options.configure = [&configured](mcp::HttpClientTransport& transport) {
        transport.set_response_timeout(std::chrono::seconds(5));
        configured = true;
    };
    options.authenticator = [&executor_given](const mcp::Executor& executor) {
        executor_given = static_cast<bool>(executor);
        return std::make_shared<FixedTokenAuthenticator>();
    };
    mcp::Client client(mcp::Endpoint::http("http://127.0.0.1:9/mcp", std::move(options)));
    EXPECT_TRUE(configured);
    EXPECT_TRUE(executor_given);
}

// The destructor waits for a launched server that outlives the closing of its standard input until
// it has been ended, also past g_CLOSE_WAIT_MS when its waits add up to more, and on_exit runs.
TEST(ClientEndpointTest, DestructionWaitsForTheServerToEndAndReportsItsExit) {
    std::atomic<bool> exited{false};
    auto process = test_server({"ignore-stdin-close"});
    process.stdin_close_wait = std::chrono::milliseconds(mcp::constants::client::g_CLOSE_WAIT_MS + 200);
    process.on_exit = [&exited](const mcp::ProcessExit&) { exited = true; };
    {
        mcp::Client client(mcp::Endpoint::stdio(process));
        client.sync().connect("endpoint-test", "1.0");
    }
    EXPECT_TRUE(exited.load());
}

/// A transport whose reads never end, not even after close().
class StuckTransport final : public mcp::ITransport {
   public:
    explicit StuckTransport(const mcp::Executor& executor) : executor_(executor.get()) {}

    mcp::Task<std::string> read_message() override {
        boost::asio::steady_timer timer(executor_, std::chrono::hours(1));
        co_await timer.async_wait(boost::asio::use_awaitable);
        co_return std::string();
    }
    mcp::Task<void> write_message(std::string_view) override { co_return; }
    void close() override {}

   private:
    boost::asio::any_io_executor executor_;
};

// When the destructor has to stop the loop, the work the loop did not finish is destroyed, and
// with it what that work held of the client.
TEST(ClientEndpointTest, DestructionFreesWhatAStoppedLoopHeld) {
    std::weak_ptr<StuckTransport> transport;
    {
        mcp::ClientOptions options;
        options.request_timeout = std::chrono::milliseconds(100);
        mcp::Client client(mcp::Endpoint::custom([&transport](const mcp::Executor& executor) {
                               auto made = std::make_shared<StuckTransport>(executor);
                               transport = made;
                               return made;
                           }),
                           options);
        EXPECT_ANY_THROW(client.sync().connect("endpoint-test", "1.0"));
        EXPECT_FALSE(transport.expired());
    }
    EXPECT_TRUE(transport.expired());
}

TEST(ClientEndpointTest, DestructionEndsACallInFlight) {
    std::future<mcp::CallToolResult> held;
    {
        mcp::Client client(mcp::Endpoint::stdio(test_server()));
        boost::asio::co_spawn(
            client.executor().get(),
            [&client]() -> mcp::Task<void> { co_await client.connect("endpoint-test", "1.0"); },
            boost::asio::use_future)
            .get();
        held = boost::asio::co_spawn(
            client.executor().get(),
            [&client]() -> mcp::Task<mcp::CallToolResult> {
                co_return co_await client.call_tool("hold", json::object());
            },
            boost::asio::use_future);
        while (client.pending_request_count() == 0) {
            std::this_thread::yield();
        }
    }
    EXPECT_THROW(static_cast<void>(held.get()), std::exception);
}

/// A port that nothing listens on: the system chose it for an acceptor that is closed again.
std::uint16_t closed_port() {
    boost::asio::io_context io;
    boost::asio::ip::tcp::acceptor acceptor(io, {boost::asio::ip::make_address("127.0.0.1"), 0});
    return acceptor.local_endpoint().port();
}

std::string url_of(std::uint16_t port) { return "http://127.0.0.1:" + std::to_string(port) + "/mcp"; }

TEST(ClientEndpointTest, AnHttpConnectionThatFailsThrowsMcpError) {
    mcp::Client client(mcp::Endpoint::http(url_of(closed_port())));
    try {
        client.sync().connect("endpoint-test", "1.0");
        FAIL() << "connect() reached a port that nothing listens on";
    } catch (const mcp::McpError& error) {
        EXPECT_EQ(error.code(), mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
        EXPECT_FALSE(error.data().has_value());
        try {
            std::rethrow_if_nested(error);
            ADD_FAILURE() << "the transport's exception is not nested";
        } catch (const mcp::TransportError& transport_error) {
            EXPECT_EQ(transport_error.kind(), mcp::TransportError::Kind::eConnect);
            EXPECT_EQ(transport_error.code(), std::errc::connection_refused) << transport_error.what();
        }
    }
}

TEST(ClientEndpointTest, AnHttpErrorStatusThrowsMcpErrorWithTheStatus) {
    mcp::Server server("bearer-test", "1.0");
    std::thread server_thread([&server] {
        server.run_http("127.0.0.1", 0, [](mcp::StreamableHttpSessionManager& http) {
            http.set_bearer_token_validator([](std::string_view token) { return token == "right"; });
        });
    });
    eventually([&] { return server.bound_port() != 0; }, std::chrono::seconds(30),
               std::chrono::milliseconds(10));
    const auto port = server.bound_port();
    std::optional<unsigned int> nested_status;
    std::optional<int> code;
    std::optional<json> data;
    if (port != 0) {
        mcp::Client client(mcp::Endpoint::http(url_of(port)));
        try {
            client.sync().connect("endpoint-test", "1.0");
        } catch (const mcp::McpError& error) {
            code = error.code();
            data = error.data();
            try {
                std::rethrow_if_nested(error);
            } catch (const mcp::HttpStatusError& http) {
                nested_status = http.status();
            } catch (...) {
                // Another nested type leaves nested_status empty, which the check below reports.
            }
        }
    }
    server.stop();
    server_thread.join();

    ASSERT_NE(port, 0U);
    EXPECT_EQ(code, mcp::constants::jsonrpc::g_CONNECTION_CLOSED);
    ASSERT_TRUE(data.has_value());
    EXPECT_EQ(data->value("httpStatus", 0U), 401U);
    EXPECT_EQ(nested_status, 401U);
}

}  // namespace client_endpoint_test
