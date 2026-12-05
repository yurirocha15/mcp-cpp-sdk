#include "mcp/client/client.hpp"
#include "mcp/core/async.hpp"
#include "support/test_utils.hpp"

#include "mcp/server/server.hpp"
#include "support/spawn.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <functional>
#include <mcp/core/constants.hpp>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace roots_test {

namespace protocol = mcp::constants::protocol;

namespace {

struct DummyInput {
    std::string text;
};

inline void to_json(nlohmann::json& j, const DummyInput& input) {
    j = nlohmann::json{{"text", input.text}};
}

inline void from_json(const nlohmann::json& j, DummyInput& input) { j.at("text").get_to(input.text); }

}  // namespace

class RootsTest : public ::testing::Test {
   protected:
    boost::asio::io_context io_ctx_;
};

TEST_F(RootsTest, ServerRequestsRootsFromClient) {
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* raw_transport = transport.get();

    mcp::Implementation server_info;
    server_info.name = "test-server";
    server_info.version = "1.0";

    mcp::ServerCapabilities caps;
    mcp::ServerCapabilities::ToolsCapability tools_cap;
    tools_cap.listChanged = true;
    caps.tools = std::move(tools_cap);

    mcp::Server server(std::move(server_info), std::move(caps));

    server.add_tool<DummyInput, mcp::CallToolResult>(
        "get_roots", "Gets roots from client",
        nlohmann::json{{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}}},
        [](mcp::Context& ctx, DummyInput /*input*/) -> mcp::Task<mcp::CallToolResult> {
            auto roots_result = co_await ctx.request_roots();

            mcp::CallToolResult tool_result;
            mcp::TextContent tc;
            std::string text;
            for (const auto& root : roots_result.roots) {
                if (!text.empty()) {
                    text += ",";
                }
                text += root.uri;
                if (root.name) {
                    text += "(" + *root.name + ")";
                }
            }
            tc.text = text;
            tool_result.content.push_back(std::move(tc));
            co_return tool_result;
        });

    std::vector<std::string> written_messages;
    raw_transport->set_on_write([&written_messages, raw_transport](std::string_view msg) {
        written_messages.emplace_back(msg);
        auto json_msg = nlohmann::json::parse(msg);

        if (json_msg.contains("method") && json_msg["method"] == "roots/list") {
            auto request_id = json_msg["id"].get<std::string>();

            mcp::ListRootsResult roots_result;
            mcp::Root root1;
            root1.uri = "file:///home/user/project";
            root1.name = "project";
            mcp::Root root2;
            root2.uri = "file:///home/user/data";
            roots_result.roots = {root1, root2};

            nlohmann::json response_json;
            response_json["jsonrpc"] = "2.0";
            response_json["id"] = request_id;
            nlohmann::json result_val = std::move(roots_result);
            response_json["result"] = std::move(result_val);

            raw_transport->enqueue_message(response_json.dump());
        } else if (json_msg.contains("result") && json_msg.value("id", "") == "req-1") {
            raw_transport->close();
        }
    });

    nlohmann::json tool_call_request;
    tool_call_request["jsonrpc"] = "2.0";
    tool_call_request["id"] = "req-1";
    tool_call_request["method"] = "tools/call";
    tool_call_request["params"] = {{"name", "get_roots"}, {"arguments", {{"text", "go"}}}};

    raw_transport->enqueue_message(
        make_initialize_request("init", {{"roots", nlohmann::json::object()}}).dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());
    raw_transport->enqueue_message(tool_call_request.dump());

    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });

    io_ctx_.run();

    ASSERT_GE(written_messages.size(), 3u);

    auto roots_message = std::ranges::find_if(written_messages, [](const std::string& message) {
        return nlohmann::json::parse(message).value("method", "") == "roots/list";
    });
    ASSERT_NE(roots_message, written_messages.end());

    auto tool_message = std::ranges::find_if(written_messages, [](const std::string& message) {
        return nlohmann::json::parse(message).value("id", "") == "req-1";
    });
    ASSERT_NE(tool_message, written_messages.end());

    auto roots_req = nlohmann::json::parse(*roots_message);
    EXPECT_EQ(roots_req["method"], "roots/list");

    auto tool_response = nlohmann::json::parse(*tool_message);
    EXPECT_EQ(tool_response["id"], "req-1");
    ASSERT_TRUE(tool_response.contains("result"));
    auto content_arr = tool_response["result"]["content"];
    ASSERT_FALSE(content_arr.empty());
    EXPECT_EQ(content_arr[0]["text"], "file:///home/user/project(project),file:///home/user/data");
}

TEST_F(RootsTest, RequestRootsWithoutSenderThrows) {
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* raw_transport = transport.get();

    mcp::Context ctx(*raw_transport);

    bool threw = false;
    mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
        try {
            co_await ctx.request_roots();
        } catch (const std::runtime_error&) {
            threw = true;
        }
        raw_transport->close();
    });

    io_ctx_.run();
    EXPECT_TRUE(threw);
}

TEST_F(RootsTest, ClientSetRootsServesRootsList) {
    auto client_transport_ptr = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* client_transport = client_transport_ptr.get();

    mcp::Client client(client_transport_ptr, io_ctx_.get_executor(), legacy_client_options());

    mcp::Root root1;
    root1.uri = "file:///workspace/src";
    root1.name = "source";
    mcp::Root root2;
    root2.uri = "file:///workspace/tests";
    root2.name = "tests";

    client.set_roots({root1, root2});

    int write_count = 0;
    std::vector<std::string> written_messages;
    client_transport->set_on_write([&write_count, &written_messages,
                                    client_transport](std::string_view msg) {
        ++write_count;
        written_messages.emplace_back(msg);
        auto json_msg = nlohmann::json::parse(msg);

        if (write_count == 1) {
            // First write is the initialize request from connect(); respond to it
            auto request_id = json_msg["id"].get<std::string>();
            EXPECT_TRUE(json_msg["params"]["capabilities"].contains("roots"));
            EXPECT_FALSE(json_msg["params"]["capabilities"]["roots"].contains("listChanged"));

            mcp::InitializeResult init_result;
            init_result.protocolVersion = std::string(protocol::g_LATEST_LEGACY_PROTOCOL_VERSION);
            init_result.serverInfo.name = "test-server";
            init_result.serverInfo.version = "1.0";

            nlohmann::json response_json;
            response_json["jsonrpc"] = "2.0";
            response_json["id"] = request_id;
            nlohmann::json result_val = std::move(init_result);
            response_json["result"] = std::move(result_val);

            client_transport->enqueue_message(response_json.dump());
        } else if (json_msg.contains("method") && json_msg["method"] == "notifications/initialized") {
            nlohmann::json roots_request;
            roots_request["jsonrpc"] = "2.0";
            roots_request["id"] = "srv-1";
            roots_request["method"] = "roots/list";
            roots_request["params"] = nlohmann::json::object();

            client_transport->enqueue_message(roots_request.dump());
        } else if (json_msg.contains("result") && json_msg.value("id", "") == "srv-1") {
            client_transport->close();
        }
    });

    mcp::Implementation client_info;
    client_info.name = "test-client";
    client_info.version = "1.0";

    mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
        co_await client.connect(std::move(client_info), mcp::ClientCapabilities{});
    });

    io_ctx_.run();

    bool found_roots_response = false;
    for (const auto& msg : written_messages) {
        auto parsed = nlohmann::json::parse(msg);
        if (parsed.contains("result") && parsed.value("id", "") == "srv-1") {
            found_roots_response = true;
            auto roots_arr = parsed["result"]["roots"];
            ASSERT_EQ(roots_arr.size(), 2u);
            EXPECT_EQ(roots_arr[0]["uri"], "file:///workspace/src");
            EXPECT_EQ(roots_arr[0]["name"], "source");
            EXPECT_EQ(roots_arr[1]["uri"], "file:///workspace/tests");
            EXPECT_EQ(roots_arr[1]["name"], "tests");
        }
    }
    EXPECT_TRUE(found_roots_response);
}

TEST_F(RootsTest, ClientSetRootsWithNotifySendsNotification) {
    auto client_transport_ptr = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* client_transport = client_transport_ptr.get();

    mcp::Client client(client_transport_ptr, io_ctx_.get_executor(), legacy_client_options());

    int write_count = 0;
    std::vector<std::string> written_messages;
    client_transport->set_on_write(
        [&write_count, &written_messages, client_transport](std::string_view msg) {
            ++write_count;
            written_messages.emplace_back(msg);
            auto json_msg = nlohmann::json::parse(msg);

            if (write_count == 1) {
                auto request_id = json_msg["id"].get<std::string>();

                mcp::InitializeResult init_result;
                init_result.protocolVersion = std::string(protocol::g_LATEST_LEGACY_PROTOCOL_VERSION);
                init_result.serverInfo.name = "test-server";
                init_result.serverInfo.version = "1.0";

                nlohmann::json response_json;
                response_json["jsonrpc"] = "2.0";
                response_json["id"] = request_id;
                nlohmann::json result_val = std::move(init_result);
                response_json["result"] = std::move(result_val);

                client_transport->enqueue_message(response_json.dump());
            } else if (json_msg.contains("method") &&
                       json_msg["method"] == "notifications/roots/list_changed") {
                client_transport->close();
            }
        });

    mcp::Implementation client_info;
    client_info.name = "test-client";
    client_info.version = "1.0";

    mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
        mcp::ClientCapabilities capabilities;
        mcp::ClientCapabilities::RootsCapability roots_capability;
        roots_capability.listChanged = true;
        capabilities.roots = std::move(roots_capability);
        co_await client.connect(std::move(client_info), capabilities);
        mcp::Root root;
        root.uri = "file:///updated/path";
        root.name = "updated";
        client.set_roots({root}, true);
    });

    io_ctx_.run();

    bool found_notification = false;
    for (const auto& msg : written_messages) {
        auto parsed = nlohmann::json::parse(msg);
        if (parsed.contains("method") && parsed["method"] == "notifications/roots/list_changed") {
            found_notification = true;
            EXPECT_EQ(parsed["jsonrpc"], "2.0");
            EXPECT_FALSE(parsed.contains("id"));
        }
    }
    EXPECT_TRUE(found_notification);
}

/// Serves @p messages to @p server over a scripted session and returns once the server has answered
/// the ping "req-1" that follows them.
void serve_then_ping(boost::asio::io_context& io_ctx, mcp::Server& server,
                     const std::vector<nlohmann::json>& messages) {
    auto transport = std::make_shared<ScriptedTransport>(io_ctx.get_executor());
    auto* raw_transport = transport.get();
    raw_transport->set_on_write([raw_transport](std::string_view msg) {
        if (nlohmann::json::parse(msg).value("id", "") == "req-1") {
            raw_transport->close();
        }
    });
    for (const auto& message : messages) {
        raw_transport->enqueue_message(message.dump());
    }
    raw_transport->enqueue_message(
        nlohmann::json{{"jsonrpc", "2.0"}, {"id", "req-1"}, {"method", "ping"}}.dump());
    mcp_test::spawn_detached(
        io_ctx, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx.get_executor()); });
    io_ctx.run();
}

nlohmann::json roots_list_changed() {
    return {{"jsonrpc", "2.0"}, {"method", "notifications/roots/list_changed"}};
}

// The callback hears the notification of an initialized session, and not one sent before the
// session was initialized.
TEST_F(RootsTest, ServerObservesRootsListChangedOfAnInitializedSession) {
    mcp::Server server("test-server", "1.0");
    int calls = 0;
    std::string principal = "unset";
    server.on_roots_list_changed([&calls, &principal](std::string_view sender) {
        ++calls;
        principal = sender;
    });

    serve_then_ping(io_ctx_, server,
                    {roots_list_changed(), make_initialize_request("init"),
                     make_initialized_notification(), roots_list_changed()});

    EXPECT_EQ(calls, 1);
    EXPECT_EQ(principal, "");
}

TEST_F(RootsTest, ExceptionFromTheRootsCallbackIsIgnored) {
    mcp::Server server("test-server", "1.0");
    int calls = 0;
    server.on_roots_list_changed([&calls](std::string_view) {
        ++calls;
        throw std::runtime_error("callback failure");
    });

    serve_then_ping(io_ctx_, server,
                    {make_initialize_request("init"), make_initialized_notification(),
                     roots_list_changed(), roots_list_changed()});

    // The session went on to the second notification and to the ping that ends the run.
    EXPECT_EQ(calls, 2);
}

// A client that did not declare roots is not asked for them, and the request that needed them is
// answered with the refusal.
TEST_F(RootsTest, AClientThatDidNotDeclareRootsIsNotAskedForThem) {
    mcp::Server server("test-server", "1.0");
    server.add_tool<nlohmann::json, nlohmann::json>(
        "roots", "Asks the client for its roots", nlohmann::json{{"type", "object"}},
        [](mcp::Context& ctx, nlohmann::json /*args*/) -> mcp::Task<nlohmann::json> {
            static_cast<void>(co_await ctx.request_roots());
            co_return nlohmann::json::object();
        });
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* raw_transport = transport.get();
    std::vector<nlohmann::json> written;
    raw_transport->set_on_write([&written, raw_transport](std::string_view text) {
        auto message = nlohmann::json::parse(text);
        if (message.contains("id") && message["id"] == "init") {
            return;
        }
        written.push_back(message);
        if (message.value("method", "") == "roots/list") {
            raw_transport->enqueue_message(
                nlohmann::json{{"jsonrpc", "2.0"},
                               {"id", message["id"]},
                               {"result", {{"roots", nlohmann::json::array()}}}}
                    .dump());
        } else if (message.contains("id") && message["id"] == "call") {
            raw_transport->close();
        }
    });
    raw_transport->enqueue_message(make_initialize_request("init").dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());
    raw_transport->enqueue_message(
        nlohmann::json{{"jsonrpc", "2.0"},
                       {"id", "call"},
                       {"method", "tools/call"},
                       {"params", {{"name", "roots"}, {"arguments", nlohmann::json::object()}}}}
            .dump());
    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });
    io_ctx_.run();

    ASSERT_EQ(written.size(), 1U);
    EXPECT_EQ(written[0]["error"]["code"],
              mcp::constants::jsonrpc::g_MISSING_REQUIRED_CLIENT_CAPABILITY)
        << written[0];
    EXPECT_EQ(written[0]["error"]["data"]["requiredCapabilities"],
              (nlohmann::json{{"roots", nlohmann::json::object()}}))
        << written[0];
}

}  // namespace roots_test
