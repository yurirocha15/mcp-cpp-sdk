#include "support/test_utils.hpp"

#include "mcp/core/async.hpp"
#include "mcp/server/request_error.hpp"
#include "mcp/server/server.hpp"
#include "support/spawn.hpp"

#include <gtest/gtest.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace server_subscriptions_test {

class ServerSubscriptionsTest : public ::testing::Test {
   protected:
    /// Runs @p server on a session that sends @p requests, at least one, after the initialize
    /// handshake, and returns what the server writes, the initialize response first, up to the
    /// answer to the last request. The transport authenticates the requests as @p principal.
    std::vector<nlohmann::json> run_session(mcp::Server& server,
                                            const std::vector<nlohmann::json>& requests,
                                            std::string principal = {}) {
        auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
        auto* raw_transport = transport.get();
        raw_transport->set_principal(std::move(principal));
        std::vector<nlohmann::json> written;
        raw_transport->set_on_write(
            [&written, raw_transport, last_id = requests.back().at("id")](std::string_view msg) {
                written.push_back(nlohmann::json::parse(msg));
                if (written.back().value("id", nlohmann::json()) == last_id) {
                    raw_transport->close();
                }
            });
        raw_transport->enqueue_message(make_initialize_request("1").dump());
        raw_transport->enqueue_message(make_initialized_notification().dump());
        for (const auto& request : requests) {
            raw_transport->enqueue_message(request.dump());
        }
        mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
            co_await server.run(transport, io_ctx_.get_executor());
        });
        io_ctx_.run();
        return written;
    }

    boost::asio::io_context io_ctx_;
};

/// A server that serves resources/subscribe, with a `trigger_update` tool that notifies the
/// subscribers of its `uri` argument and a `session_key` tool that answers with its session key.
std::unique_ptr<mcp::Server> make_subscription_server() {
    mcp::ServerCapabilities caps;
    mcp::ServerCapabilities::ResourcesCapability resources;
    resources.subscribe = true;
    caps.resources = std::move(resources);
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    auto server = std::make_unique<mcp::Server>(mcp::Implementation{"test-server", "1.0"}, caps);
    auto* raw_server = server.get();
    server->add_tool<nlohmann::json, nlohmann::json>(
        "trigger_update", "Notifies the subscribers of a resource", nlohmann::json{{"type", "object"}},
        [raw_server](mcp::Context& /*ctx*/, nlohmann::json args) -> mcp::Task<nlohmann::json> {
            co_await raw_server->notify_resource_updated(args.at("uri").get<std::string>());
            co_return nlohmann::json::object();
        });
    server->add_tool<nlohmann::json, nlohmann::json>(
        "session_key", "Answers with the session key", nlohmann::json{{"type", "object"}},
        [](mcp::Context& ctx, nlohmann::json /*args*/) -> mcp::Task<nlohmann::json> {
            co_return nlohmann::json{{"key", ctx.session_key()}};
        });
    return server;
}

nlohmann::json resource_request(std::string_view id, std::string_view method, std::string_view uri) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", {{"uri", uri}}}};
}

TEST_F(ServerSubscriptionsTest, SubscribeAndUnsubscribeReturnEmptyResults) {
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* raw_transport = transport.get();

    mcp::Implementation info;
    info.name = "test-server";
    info.version = "1.0";

    mcp::ServerCapabilities caps;
    mcp::ServerCapabilities::ResourcesCapability res_cap;
    res_cap.subscribe = true;
    caps.resources = std::move(res_cap);

    mcp::Server server(std::move(info), std::move(caps));

    std::vector<nlohmann::json> responses;
    raw_transport->set_on_write([&responses, raw_transport](std::string_view msg) {
        responses.push_back(nlohmann::json::parse(msg));
        // init + subscribe + unsubscribe = 3
        if (responses.size() == 3) {
            raw_transport->close();
        }
    });

    raw_transport->enqueue_message(make_initialize_request("1").dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());

    nlohmann::json sub_req;
    sub_req["jsonrpc"] = "2.0";
    sub_req["id"] = "2";
    sub_req["method"] = "resources/subscribe";
    sub_req["params"] = nlohmann::json{{"uri", "file:///test.txt"}};
    raw_transport->enqueue_message(sub_req.dump());

    nlohmann::json unsub_req;
    unsub_req["jsonrpc"] = "2.0";
    unsub_req["id"] = "3";
    unsub_req["method"] = "resources/unsubscribe";
    unsub_req["params"] = nlohmann::json{{"uri", "file:///test.txt"}};
    raw_transport->enqueue_message(unsub_req.dump());

    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });

    io_ctx_.run();

    ASSERT_EQ(responses.size(), 3);
    EXPECT_EQ(responses[1]["id"], "2");
    ASSERT_TRUE(responses[1].contains("result"));
    EXPECT_EQ(responses[1]["result"], nlohmann::json::object());
    EXPECT_EQ(responses[2]["id"], "3");
    EXPECT_EQ(responses[2]["result"], nlohmann::json::object());
}

TEST_F(ServerSubscriptionsTest, NotifyResourceUpdatedSendsToSubscribers) {
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* raw_transport = transport.get();

    mcp::Implementation info;
    info.name = "test-server";
    info.version = "1.0";

    mcp::ServerCapabilities caps;
    mcp::ServerCapabilities::ResourcesCapability res_cap;
    res_cap.subscribe = true;
    caps.resources = std::move(res_cap);
    mcp::ServerCapabilities::ToolsCapability tools_cap;
    caps.tools = std::move(tools_cap);

    mcp::Server server(std::move(info), std::move(caps));

    struct TriggerParams {
        std::string uri;
    };
    struct TriggerResult {
        bool triggered = true;
    };

    server.add_tool<nlohmann::json, nlohmann::json>(
        "trigger_update", "Triggers a resource update", nlohmann::json{{"type", "object"}},
        [&server](mcp::Context& /*ctx*/, nlohmann::json params) -> mcp::Task<nlohmann::json> {
            auto uri = params.at("uri").get<std::string>();
            co_await server.notify_resource_updated(uri);
            co_return nlohmann::json{{"triggered", true}};
        });

    std::vector<nlohmann::json> responses;
    raw_transport->set_on_write([&responses, raw_transport](std::string_view msg) {
        responses.push_back(nlohmann::json::parse(msg));
        // init + subscribe result + resource updated notification + tool result = 4
        if (responses.size() == 4) {
            raw_transport->close();
        }
    });

    raw_transport->enqueue_message(make_initialize_request("1").dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());

    nlohmann::json sub_req;
    sub_req["jsonrpc"] = "2.0";
    sub_req["id"] = "2";
    sub_req["method"] = "resources/subscribe";
    sub_req["params"] = nlohmann::json{{"uri", "file:///watched.txt"}};
    raw_transport->enqueue_message(sub_req.dump());

    nlohmann::json call_req;
    call_req["jsonrpc"] = "2.0";
    call_req["id"] = "3";
    call_req["method"] = "tools/call";
    call_req["params"] =
        nlohmann::json{{"name", "trigger_update"}, {"arguments", {{"uri", "file:///watched.txt"}}}};
    raw_transport->enqueue_message(call_req.dump());

    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });

    io_ctx_.run();

    ASSERT_EQ(responses.size(), 4);

    EXPECT_EQ(responses[1]["id"], "2");
    EXPECT_EQ(responses[1]["result"], nlohmann::json::object());

    auto& notif = responses[2];
    EXPECT_EQ(notif["method"], "notifications/resources/updated");
    EXPECT_FALSE(notif.contains("id"));
    EXPECT_EQ(notif["params"]["uri"], "file:///watched.txt");

    EXPECT_EQ(responses[3]["id"], "3");
    ASSERT_TRUE(responses[3].contains("result"));
}

TEST_F(ServerSubscriptionsTest, NotifyResourceUpdatedNotSentForUnsubscribedUri) {
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* raw_transport = transport.get();

    mcp::Implementation info;
    info.name = "test-server";
    info.version = "1.0";

    mcp::ServerCapabilities caps;
    mcp::ServerCapabilities::ToolsCapability tools_cap;
    caps.tools = std::move(tools_cap);

    mcp::Server server(std::move(info), std::move(caps));

    server.add_tool<nlohmann::json, nlohmann::json>(
        "trigger_update", "Triggers update for unsubscribed", nlohmann::json{{"type", "object"}},
        [&server](mcp::Context& /*ctx*/, nlohmann::json params) -> mcp::Task<nlohmann::json> {
            auto uri = params.at("uri").get<std::string>();
            co_await server.notify_resource_updated(uri);
            co_return nlohmann::json{{"triggered", true}};
        });

    std::vector<nlohmann::json> responses;
    raw_transport->set_on_write([&responses, raw_transport](std::string_view msg) {
        responses.push_back(nlohmann::json::parse(msg));
        // init + tool result = 2 (no notification because not subscribed)
        if (responses.size() == 2) {
            raw_transport->close();
        }
    });

    raw_transport->enqueue_message(make_initialize_request("1").dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());

    nlohmann::json call_req;
    call_req["jsonrpc"] = "2.0";
    call_req["id"] = "2";
    call_req["method"] = "tools/call";
    call_req["params"] = nlohmann::json{{"name", "trigger_update"},
                                        {"arguments", {{"uri", "file:///not-subscribed.txt"}}}};
    raw_transport->enqueue_message(call_req.dump());

    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });

    io_ctx_.run();

    ASSERT_EQ(responses.size(), 2);
    EXPECT_EQ(responses[0]["id"], "1");
    EXPECT_EQ(responses[1]["id"], "2");
}

TEST_F(ServerSubscriptionsTest, TheCallbacksGetTheSessionAndPrincipalOfTheRequest) {
    auto server = make_subscription_server();
    std::vector<std::uint64_t> keys;
    std::vector<std::string> principals;
    const auto record = [&keys, &principals](const mcp::Context& ctx, std::string_view /*uri*/) {
        keys.push_back(ctx.session_key());
        principals.emplace_back(ctx.principal());
    };
    server->on_subscribe(record);
    server->on_unsubscribe(record);
    std::vector<std::string> middleware_principals;
    server->use([&middleware_principals](mcp::Context& ctx, const nlohmann::json& params,
                                         mcp::TypeErasedHandler next) -> mcp::Task<nlohmann::json> {
        if (params.contains("uri")) {
            middleware_principals.emplace_back(ctx.principal());
        }
        co_return co_await next(ctx, params);
    });

    const auto written = run_session(*server,
                                     {resource_request("2", "resources/subscribe", "file:///a.txt"),
                                      resource_request("3", "resources/unsubscribe", "file:///a.txt"),
                                      make_tool_call_request("4", "session_key")},
                                     "alice");

    ASSERT_EQ(written.size(), 4U);
    const auto session_key = written[3]["result"]["structuredContent"]["key"].get<std::uint64_t>();
    EXPECT_NE(session_key, 0U);
    EXPECT_EQ(keys, (std::vector<std::uint64_t>{session_key, session_key}));
    EXPECT_EQ(principals, (std::vector<std::string>{"alice", "alice"}));
    EXPECT_EQ(middleware_principals, (std::vector<std::string>{"alice", "alice"}));
}

// The callback's RequestError answers the request, and the session gets no updates of the resource.
TEST_F(ServerSubscriptionsTest, ASubscriptionTheCallbackRefusesIsNotRecorded) {
    auto server = make_subscription_server();
    server->on_subscribe([](const mcp::Context& /*ctx*/, std::string_view uri) {
        throw mcp::RequestError(-32001, "Not allowed", nlohmann::json{{"uri", std::string(uri)}});
    });

    const auto written = run_session(
        *server, {resource_request("2", "resources/subscribe", "file:///a.txt"),
                  make_tool_call_request("3", "trigger_update", {{"uri", "file:///a.txt"}})});

    ASSERT_EQ(written.size(), 3U);
    ASSERT_TRUE(written[1].contains("error")) << written[1];
    EXPECT_EQ(written[1]["error"]["code"], -32001);
    EXPECT_EQ(written[1]["error"]["message"], "Not allowed");
    EXPECT_EQ(written[1]["error"]["data"], (nlohmann::json{{"uri", "file:///a.txt"}}));
    EXPECT_EQ(written[2]["id"], "3") << written[2];
}

TEST_F(ServerSubscriptionsTest, AnUnsubscribeTheCallbackRefusesKeepsTheSubscription) {
    auto server = make_subscription_server();
    server->on_unsubscribe([](const mcp::Context& /*ctx*/, std::string_view /*uri*/) {
        throw mcp::RequestError(-32001, "Not allowed");
    });

    const auto written = run_session(
        *server, {resource_request("2", "resources/subscribe", "file:///a.txt"),
                  resource_request("3", "resources/unsubscribe", "file:///a.txt"),
                  make_tool_call_request("4", "trigger_update", {{"uri", "file:///a.txt"}})});

    ASSERT_EQ(written.size(), 5U);
    EXPECT_EQ(written[2]["error"]["code"], -32001) << written[2];
    EXPECT_EQ(written[3]["method"], "notifications/resources/updated") << written[3];
}

TEST_F(ServerSubscriptionsTest, OnSessionEndReportsTheSessionOnceItsTransportCloses) {
    auto server = make_subscription_server();
    std::vector<std::uint64_t> ended;
    server->on_session_end([&ended](std::uint64_t session_key) { ended.push_back(session_key); });

    const auto written = run_session(*server, {make_tool_call_request("2", "session_key")});

    ASSERT_EQ(written.size(), 2U);
    const auto session_key = written[1]["result"]["structuredContent"]["key"].get<std::uint64_t>();
    EXPECT_NE(session_key, 0U);
    EXPECT_EQ(ended, std::vector<std::uint64_t>{session_key});
}

TEST_F(ServerSubscriptionsTest, OnSessionEndReportsTheSessionWhenTheServerIsDestroyed) {
    auto server = make_subscription_server();
    std::vector<std::uint64_t> ended;
    server->on_session_end([&ended](std::uint64_t session_key) { ended.push_back(session_key); });
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    std::uint64_t session_key = 0;
    transport->set_on_write([&session_key](std::string_view msg) {
        const auto message = nlohmann::json::parse(msg);
        if (message.value("id", nlohmann::json()) == "2") {
            session_key = message["result"]["structuredContent"]["key"].get<std::uint64_t>();
        }
    });
    transport->enqueue_message(make_initialize_request("1").dump());
    transport->enqueue_message(make_initialized_notification().dump());
    transport->enqueue_message(make_tool_call_request("2", "session_key").dump());
    mcp_test::spawn_detached(io_ctx_, [&, raw_server = server.get()]() -> mcp::Task<void> {
        co_await raw_server->run(transport, io_ctx_.get_executor());
    });
    while (session_key == 0) {
        ASSERT_NE(io_ctx_.run_one(), 0U);
    }

    // The run is still waiting for the next message.
    server.reset();
    EXPECT_EQ(ended, std::vector<std::uint64_t>{session_key});
    io_ctx_.restart();
    io_ctx_.run();
    EXPECT_EQ(ended, std::vector<std::uint64_t>{session_key});
}

}  // namespace server_subscriptions_test
