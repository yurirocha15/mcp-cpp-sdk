#include "support/hang_guard.hpp"
#include "support/test_utils.hpp"

#include "mcp/core/async.hpp"
#include "mcp/detail/protocol/schema_cache.hpp"
#include "mcp/protocol/schema.hpp"
#include "mcp/server/server.hpp"
#include "support/spawn.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <mcp/core/constants.hpp>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace server_tool_test {

class ServerToolTest : public ::testing::Test {
   protected:
    boost::asio::io_context io_ctx_;

    struct ServerSetup {
        std::shared_ptr<mcp::ITransport> transport;
        ScriptedTransport* raw_transport;
        mcp::Server server;

        ServerSetup(boost::asio::io_context& io_ctx, mcp::ServerCapabilities caps)
            : transport(std::make_shared<ScriptedTransport>(io_ctx.get_executor())),
              raw_transport(static_cast<ScriptedTransport*>(transport.get())),
              server(
                  [] {
                      mcp::Implementation info;
                      info.name = "test-server";
                      info.version = "1.0";
                      return info;
                  }(),
                  std::move(caps)) {}
    };

    std::vector<nlohmann::json> call_tool(ServerSetup& setup, std::string name,
                                          nlohmann::json arguments = nlohmann::json::object()) {
        return call_tool(setup, std::move(name), io_ctx_, std::move(arguments));
    }

    static std::vector<nlohmann::json> call_tool(ServerSetup& setup, std::string name,
                                                 boost::asio::io_context& io_ctx,
                                                 nlohmann::json arguments = nlohmann::json::object()) {
        std::vector<nlohmann::json> responses;
        setup.raw_transport->set_on_write([&responses, &setup](std::string_view message) {
            responses.push_back(nlohmann::json::parse(message));
            if (responses.size() == 2) {
                setup.raw_transport->close();
            }
        });
        setup.raw_transport->enqueue_message(make_initialize_request("1").dump());
        setup.raw_transport->enqueue_message(make_initialized_notification().dump());
        setup.raw_transport->enqueue_message(
            nlohmann::json{{"jsonrpc", "2.0"},
                           {"id", "2"},
                           {"method", "tools/call"},
                           {"params", {{"name", std::move(name)}, {"arguments", std::move(arguments)}}}}
                .dump());

        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            co_await setup.server.run(setup.transport, io_ctx.get_executor());
        });
        io_ctx.run();
        return responses;
    }
};

TEST_F(ServerToolTest, NonTemplateSyncHandlerReturnsResult) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    ServerSetup setup(io_ctx_, std::move(caps));

    setup.server.add_tool(
        "greet", "Greets a user",
        nlohmann::json{{"type", "object"}, {"properties", {{"name", {{"type", "string"}}}}}},
        [](const nlohmann::json& params) -> nlohmann::json {
            return {{"message", "Hello, " + params.at("name").get<std::string>() + "!"}};
        });

    std::vector<nlohmann::json> responses;
    setup.raw_transport->set_on_write([&responses, &setup](std::string_view msg) {
        responses.push_back(nlohmann::json::parse(msg));
        if (responses.size() == 2) {
            setup.raw_transport->close();
        }
    });

    setup.raw_transport->enqueue_message(make_initialize_request("1").dump());
    setup.raw_transport->enqueue_message(make_initialized_notification().dump());

    nlohmann::json call_req;
    call_req["jsonrpc"] = "2.0";
    call_req["id"] = "2";
    call_req["method"] = "tools/call";
    call_req["params"] = {{"name", "greet"}, {"arguments", {{"name", "Alice"}}}};
    setup.raw_transport->enqueue_message(call_req.dump());

    mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
        co_await setup.server.run(setup.transport, io_ctx_.get_executor());
    });

    io_ctx_.run();

    ASSERT_EQ(responses.size(), 2);
    EXPECT_EQ(responses[1]["id"], "2");
    ASSERT_TRUE(responses[1].contains("result"));
    EXPECT_EQ(responses[1]["result"]["structuredContent"]["message"], "Hello, Alice!");
    EXPECT_EQ(responses[1]["result"]["content"][0]["type"], "text");
}

TEST_F(ServerToolTest, NonStdExceptionFromHandlerBecomesToolError) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    ServerSetup setup(io_ctx_, std::move(caps));

    setup.server.add_tool("fail", "Throws something that is not a std::exception",
                          nlohmann::json{{"type", "object"}},
                          [](const nlohmann::json&) -> nlohmann::json { throw 42; });

    std::vector<nlohmann::json> responses;
    boost::asio::steady_timer watchdog(io_ctx_);

    setup.raw_transport->set_on_write([&responses, &setup, &watchdog](std::string_view message) {
        responses.push_back(nlohmann::json::parse(message));
        if (responses.size() == 2) {
            watchdog.cancel();
            setup.raw_transport->close();
        }
    });

    setup.raw_transport->enqueue_message(make_initialize_request("1").dump());
    setup.raw_transport->enqueue_message(make_initialized_notification().dump());
    setup.raw_transport->enqueue_message(
        nlohmann::json{{"jsonrpc", "2.0"},
                       {"id", "2"},
                       {"method", "tools/call"},
                       {"params", {{"name", "fail"}, {"arguments", nlohmann::json::object()}}}}
            .dump());

    // Only the second response closes the transport. Bound the wait, or a regression that leaves
    // the request unanswered hangs the suite instead of failing it.
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&setup](const boost::system::error_code& error) {
        if (!error) {
            setup.raw_transport->close();
        }
    });

    mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
        co_await setup.server.run(setup.transport, io_ctx_.get_executor());
    });

    io_ctx_.run();

    ASSERT_EQ(responses.size(), 2) << "the tools/call request went unanswered";
    EXPECT_EQ(responses[1]["id"], "2");
    ASSERT_TRUE(responses[1].contains("result")) << responses[1].dump();
    EXPECT_TRUE(responses[1]["result"]["isError"].get<bool>());
}

TEST_F(ServerToolTest, NonTemplateSyncHandlerReturningCallToolResultIsNotRewrapped) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    ServerSetup setup(io_ctx_, std::move(caps));

    setup.server.add_tool("greet", "Greets a user", nlohmann::json{{"type", "object"}},
                          [](const nlohmann::json&) -> nlohmann::json {
                              return nlohmann::json(mcp::make_tool_text_result("Hello, Alice!"));
                          });

    auto responses = call_tool(setup, "greet");

    ASSERT_EQ(responses.size(), 2);
    ASSERT_TRUE(responses[1].contains("result"));
    EXPECT_EQ(responses[1]["result"]["content"][0]["text"], "Hello, Alice!");
    EXPECT_FALSE(responses[1]["result"].contains("structuredContent"));
}

TEST_F(ServerToolTest, NonTemplateSyncHandlerReturningErrorResultKeepsItsErrorFlag) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    ServerSetup setup(io_ctx_, std::move(caps));

    setup.server.add_tool("deny", "Denies every call", nlohmann::json{{"type", "object"}},
                          [](const nlohmann::json&) -> nlohmann::json {
                              return nlohmann::json(mcp::make_tool_error_result("not permitted"));
                          });

    auto responses = call_tool(setup, "deny");

    ASSERT_EQ(responses.size(), 2);
    ASSERT_TRUE(responses[1].contains("result"));
    EXPECT_TRUE(responses[1]["result"]["isError"].get<bool>());
    EXPECT_EQ(responses[1]["result"]["content"][0]["text"], "not permitted");
}

TEST_F(ServerToolTest, NonTemplateSyncHandlerReturningLiteralResultJsonIsNotRewrapped) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    ServerSetup setup(io_ctx_, std::move(caps));

    setup.server.add_tool(
        "echo", "Echoes a message", nlohmann::json{{"type", "object"}},
        [](const nlohmann::json&) -> nlohmann::json {
            return nlohmann::json{{"content", nlohmann::json::array({nlohmann::json{
                                                  {"type", "text"}, {"text", "hello"}}})}};
        });

    auto responses = call_tool(setup, "echo");

    ASSERT_EQ(responses.size(), 2);
    ASSERT_TRUE(responses[1].contains("result"));
    ASSERT_EQ(responses[1]["result"]["content"].size(), 1);
    EXPECT_EQ(responses[1]["result"]["content"][0]["text"], "hello");
    EXPECT_FALSE(responses[1]["result"].contains("structuredContent"));
}

// Only an object made entirely of CallToolResult members is passed through. Domain data is wrapped
// whatever its "content" holds, so the shape of the response does not depend on the data.
TEST_F(ServerToolTest, DomainObjectNamedContentIsStillWrapped) {
    const std::vector<nlohmann::json> domain_values = {
        {{"content", nlohmann::json::array({"first", "second"})}},
        {{"content", nlohmann::json::array()}},
        {{"content", nlohmann::json::array()}, {"total", 0}, {"page", 1}},
        {{"content", nlohmann::json::array({nlohmann::json{{"type", "text"}, {"text", "row"}}})},
         {"total", 1}},
    };

    for (const auto& value : domain_values) {
        SCOPED_TRACE(value.dump());
        boost::asio::io_context io_ctx;
        mcp::ServerCapabilities caps;
        caps.tools = mcp::ServerCapabilities::ToolsCapability{};
        ServerSetup setup(io_ctx, std::move(caps));

        setup.server.add_tool("fetch", "Returns domain data", nlohmann::json{{"type", "object"}},
                              [value](const nlohmann::json&) -> nlohmann::json { return value; });

        auto responses = call_tool(setup, "fetch", io_ctx);

        ASSERT_EQ(responses.size(), 2);
        ASSERT_TRUE(responses[1].contains("result")) << responses[1].dump();
        EXPECT_EQ(responses[1]["result"]["structuredContent"], value);
        EXPECT_EQ(responses[1]["result"]["content"][0]["type"], "text");
    }
}

TEST_F(ServerToolTest, SyncHandlerExceptionTextIsSanitizedBeforeItReachesThePeer) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    ServerSetup setup(io_ctx_, std::move(caps));

    setup.server.add_tool("fail", "Always fails", nlohmann::json{{"type", "object"}},
                          [](const nlohmann::json&) -> nlohmann::json {
                              throw std::runtime_error("broke\nat /opt/internal/secret.cpp:12");
                          });

    auto responses = call_tool(setup, "fail");

    ASSERT_EQ(responses.size(), 2);
    ASSERT_TRUE(responses[1].contains("result"));
    EXPECT_TRUE(responses[1]["result"]["isError"].get<bool>());
    auto text = responses[1]["result"]["content"][0]["text"].get<std::string>();
    EXPECT_EQ(text.find('\n'), std::string::npos);
    EXPECT_NE(text.find("broke"), std::string::npos);
}

TEST_F(ServerToolTest, NonTemplateToolAppearsInToolsList) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    ServerSetup setup(io_ctx_, std::move(caps));

    nlohmann::json schema = {{"type", "object"}, {"properties", {{"x", {{"type", "integer"}}}}}};
    setup.server.add_tool("echo", "Echoes input", schema,
                          [](const nlohmann::json& params) -> nlohmann::json { return params; });

    std::vector<nlohmann::json> responses;
    setup.raw_transport->set_on_write([&responses, &setup](std::string_view msg) {
        responses.push_back(nlohmann::json::parse(msg));
        if (responses.size() == 2) {
            setup.raw_transport->close();
        }
    });

    setup.raw_transport->enqueue_message(make_initialize_request("1").dump());
    setup.raw_transport->enqueue_message(make_initialized_notification().dump());

    nlohmann::json list_req;
    list_req["jsonrpc"] = "2.0";
    list_req["id"] = "2";
    list_req["method"] = "tools/list";
    list_req["params"] = nlohmann::json::object();
    setup.raw_transport->enqueue_message(list_req.dump());

    mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
        co_await setup.server.run(setup.transport, io_ctx_.get_executor());
    });

    io_ctx_.run();

    ASSERT_EQ(responses.size(), 2);
    auto tools_arr = responses[1]["result"]["tools"];
    ASSERT_EQ(tools_arr.size(), 1);
    EXPECT_EQ(tools_arr[0]["name"], "echo");
    EXPECT_EQ(tools_arr[0]["description"], "Echoes input");
    EXPECT_EQ(tools_arr[0]["inputSchema"], schema);
}

TEST_F(ServerToolTest, ResultHelpersProduceProtocolValidShapes) {
    nlohmann::json text = mcp::make_tool_text_result("done");
    ASSERT_EQ(text["content"].size(), 1);
    EXPECT_EQ(text["content"][0], nlohmann::json({{"type", "text"}, {"text", "done"}}));

    nlohmann::json error = mcp::make_tool_error_result("failed");
    EXPECT_TRUE(error["isError"].get<bool>());
    EXPECT_EQ(error["content"][0]["text"], "failed");

    nlohmann::json structured = mcp::make_tool_structured_result({{"answer", 42}}, "forty-two");
    EXPECT_EQ(structured["structuredContent"]["answer"], 42);
    EXPECT_EQ(structured["content"][0]["text"], "forty-two");
    // Any JSON value is a valid structuredContent from 2026-07-28 on; the server decides per
    // request which of them it may send.
    nlohmann::json array = mcp::make_tool_structured_result(nlohmann::json::array({1, 2}));
    EXPECT_EQ(array["structuredContent"], nlohmann::json::array({1, 2}));
}

TEST_F(ServerToolTest, RawToolAcceptsCompleteCallToolResult) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    ServerSetup setup(io_ctx_, std::move(caps));

    mcp::Tool tool;
    tool.name = "raw";
    tool.inputSchema = {{"type", "object"}};
    setup.server.add_raw_tool(tool, [](const nlohmann::json&) -> nlohmann::json {
        return mcp::make_tool_text_result("raw result");
    });

    auto responses = call_tool(setup, "raw");

    ASSERT_EQ(responses.size(), 2);
    EXPECT_EQ(responses[1]["result"]["content"][0]["text"], "raw result");
    EXPECT_FALSE(responses[1]["result"].contains("structuredContent"));
}

TEST_F(ServerToolTest, RawToolRejectsIncompleteCallToolResult) {
    const std::vector<std::pair<nlohmann::json, std::string>> cases = {
        {{{"message", "not a CallToolResult"}},
         "Raw tool result must be a CallToolResult object with content"},
        {nlohmann::json("just text"), "Raw tool result must be a CallToolResult object with content"},
        {{{"content", nlohmann::json::array()}, {"_meta", "owner"}},
         "CallToolResult _meta must be a JSON object"},
    };
    for (const auto& [result, message] : cases) {
        SCOPED_TRACE(result.dump());
        boost::asio::io_context io_ctx;
        mcp::ServerCapabilities caps;
        caps.tools = mcp::ServerCapabilities::ToolsCapability{};
        ServerSetup setup(io_ctx, std::move(caps));

        mcp::Tool tool;
        tool.name = "invalid-raw";
        tool.inputSchema = {{"type", "object"}};
        setup.server.add_raw_tool(tool,
                                  [result](const nlohmann::json&) -> nlohmann::json { return result; });

        auto responses = call_tool(setup, "invalid-raw", io_ctx);

        ASSERT_EQ(responses.size(), 2);
        EXPECT_EQ(responses[1]["error"]["code"], mcp::constants::jsonrpc::g_INTERNAL_ERROR);
        EXPECT_EQ(responses[1]["error"]["message"], message);
    }
}

// A value that is neither an object nor a string becomes the text of the result, as JSON, and no
// structuredContent, which before 2026-07-28 must be an object.
TEST_F(ServerToolTest, NonTemplateSyncHandlerReturningAScalarOrListAnswersWithItsText) {
    const std::vector<nlohmann::json> values = {nlohmann::json(42), nlohmann::json::array({1, "a"}),
                                                nlohmann::json(true), nlohmann::json(nullptr)};
    for (const auto& value : values) {
        SCOPED_TRACE(value.dump());
        boost::asio::io_context io_ctx;
        mcp::ServerCapabilities caps;
        caps.tools = mcp::ServerCapabilities::ToolsCapability{};
        ServerSetup setup(io_ctx, std::move(caps));

        setup.server.add_tool("fetch", "Returns a value", nlohmann::json{{"type", "object"}},
                              [value](const nlohmann::json&) -> nlohmann::json { return value; });

        auto responses = call_tool(setup, "fetch", io_ctx);

        ASSERT_EQ(responses.size(), 2);
        ASSERT_TRUE(responses[1].contains("result")) << responses[1];
        EXPECT_EQ(responses[1]["result"]["content"],
                  nlohmann::json::array({{{"type", "text"}, {"text", value.dump()}}}));
        EXPECT_FALSE(responses[1]["result"].contains("structuredContent"));
    }
}

namespace {

mcp::Server make_tool_server() {
    mcp::Implementation info;
    info.name = "schema-server";
    info.version = "1.0";
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    return {info, caps};
}

mcp::Tool tool_with_input(const nlohmann::json& input_schema) {
    mcp::Tool tool;
    tool.name = "t";
    tool.inputSchema = input_schema;
    return tool;
}

nlohmann::json raw_result(const nlohmann::json& /*arguments*/) {
    return mcp::make_tool_text_result("ok");
}

/// The category of the SchemaError registering @p tool throws, after checking that the message
/// names the tool and @p field.
mcp::SchemaError::Category registration_error(const mcp::Tool& tool, std::string_view field) {
    auto server = make_tool_server();
    try {
        server.add_raw_tool(tool, raw_result);
    } catch (const mcp::SchemaError& error) {
        const std::string message = error.what();
        EXPECT_NE(message.find("Tool '" + tool.name + "'"), std::string::npos) << message;
        EXPECT_NE(message.find(field), std::string::npos) << message;
        return error.category();
    }
    ADD_FAILURE() << "tool registered: " << nlohmann::json(tool).dump();
    return mcp::SchemaError::Category::eInvalidSchema;
}

}  // namespace

// A pattern that cannot be used is reported only when the input schema has no other problem.
TEST(ServerToolSchema, InputSchemaProblemsAreReportedBeforeAPattern) {
    const nlohmann::json lookahead = {{"type", "string"}, {"pattern", "(?=x)"}};
    EXPECT_EQ(
        registration_error(tool_with_input({{"type", "array"}, {"items", lookahead}}), "inputSchema"),
        mcp::SchemaError::Category::eInvalidSchema);
    EXPECT_EQ(registration_error(
                  tool_with_input({{"type", "object"},
                                   {"properties",
                                    {{"a", lookahead},
                                     {"b", {{"type", "string"}, {"x-mcp-header", "bad header"}}}}}}),
                  "inputSchema"),
              mcp::SchemaError::Category::eInvalidSchema);
    EXPECT_EQ(
        registration_error(tool_with_input({{"type", "object"}, {"properties", {{"a", lookahead}}}}),
                           "inputSchema"),
        mcp::SchemaError::Category::eUnsupportedPattern);
}

TEST(ServerToolSchema, InvalidInputSchemaIsRefused) {
    EXPECT_EQ(registration_error(tool_with_input({{"type", "object"}, {"properties", nullptr}}),
                                 "inputSchema"),
              mcp::SchemaError::Category::eInvalidSchema);
    EXPECT_EQ(
        registration_error(tool_with_input({{"type", "object"}, {"required", "a"}}), "inputSchema"),
        mcp::SchemaError::Category::eInvalidSchema);
}

TEST(ServerToolSchema, InputSchemaMustBeAnObject) {
    for (const auto& schema :
         {nlohmann::json(), nlohmann::json(true), nlohmann::json::array(), nlohmann::json("object")}) {
        SCOPED_TRACE(schema.dump());
        EXPECT_EQ(registration_error(tool_with_input(schema), "inputSchema"),
                  mcp::SchemaError::Category::eInvalidSchema);
    }
}

TEST(ServerToolSchema, InputSchemaMustDeclareObjectType) {
    for (const auto& schema : {nlohmann::json::object(), nlohmann::json{{"type", "string"}},
                               nlohmann::json{{"type", {"object", "null"}}},
                               nlohmann::json{{"properties", {{"a", {{"type", "string"}}}}}}}) {
        SCOPED_TRACE(schema.dump());
        EXPECT_EQ(registration_error(tool_with_input(schema), "inputSchema"),
                  mcp::SchemaError::Category::eInvalidSchema);
    }
}

TEST(ServerToolSchema, UnsupportedDialectIsRefused) {
    EXPECT_EQ(registration_error(
                  tool_with_input({{"$schema", "https://example.com/my-dialect"}, {"type", "object"}}),
                  "inputSchema"),
              mcp::SchemaError::Category::eUnsupportedDialect);
}

TEST(ServerToolSchema, RemoteReferenceIsRefused) {
    EXPECT_EQ(registration_error(
                  tool_with_input(
                      {{"type", "object"},
                       {"properties", {{"a", {{"$ref", "https://example.com/schemas/a.json"}}}}}}),
                  "inputSchema"),
              mcp::SchemaError::Category::eUnresolvedRef);
}

TEST(ServerToolSchema, InvalidOutputSchemaIsRefused) {
    auto tool = tool_with_input({{"type", "object"}});
    tool.outputSchema = {{"type", "object"}, {"properties", {{"n", {{"minimum", "zero"}}}}}};
    EXPECT_EQ(registration_error(tool, "outputSchema"), mcp::SchemaError::Category::eInvalidSchema);
    tool.outputSchema = true;
    EXPECT_EQ(registration_error(tool, "outputSchema"), mcp::SchemaError::Category::eInvalidSchema);

    auto server = make_tool_server();
    EXPECT_THROW((server.add_tool<nlohmann::json, nlohmann::json>(
                     "typed", "typed tool", {{"type", "object"}}, {{"type", "objekt"}},
                     [](const nlohmann::json& args) { return args; })),
                 mcp::SchemaError);
}

TEST(ServerToolSchema, AcceptsAnyKeywordOf2020_12) {
    const auto schema = nlohmann::json::parse(R"({
        "type": "object",
        "$defs": {"id": {"type": "string", "pattern": "^[a-z]+-[0-9]+$"}},
        "properties": {
            "id": {"$ref": "#/$defs/id"},
            "mode": {"type": "string", "enum": ["a", "b"], "x-mcp-header": "Mode"},
            "pair": {"type": "array", "prefixItems": [{"type": "string"}, {"type": "integer"}]},
            "choice": {"oneOf": [{"type": "string"}, {"type": "integer", "minimum": 0}]}
        },
        "required": ["id"],
        "if": {"properties": {"mode": {"const": "a"}}},
        "then": {"required": ["pair"]},
        "dependentSchemas": {"pair": {"not": {"required": ["choice"]}}},
        "unevaluatedProperties": false
    })");
    auto tool = tool_with_input(schema);
    tool.outputSchema = nlohmann::json::parse(R"({"anyOf": [{"type": "object"}, {"type": "array"}]})");
    auto server = make_tool_server();
    EXPECT_NO_THROW(server.add_raw_tool(tool, raw_result));
}

TEST(ServerToolSchema, RefusedToolIsNotRegistered) {
    auto server = make_tool_server();
    EXPECT_THROW(server.add_raw_tool(tool_with_input(nlohmann::json()), raw_result), mcp::SchemaError);
    EXPECT_NO_THROW(server.add_raw_tool(tool_with_input({{"type", "object"}}), raw_result));
    EXPECT_THROW(server.add_raw_tool(tool_with_input({{"type", "object"}}), raw_result),
                 std::invalid_argument);
}

namespace {

/// The answer to a tools/list sent straight to @p server, outside any session.
nlohmann::json list_tools_directly(mcp::Server& server) {
    boost::asio::io_context io_ctx;
    nlohmann::json response;
    mcp_test::spawn_then(io_ctx,
                         server.dispatch_request_direct({{"jsonrpc", "2.0"},
                                                         {"id", 1},
                                                         {"method", "tools/list"},
                                                         {"params", nlohmann::json::object()}}),
                         [&response](std::exception_ptr error, std::string wire) {
                             EXPECT_EQ(error, nullptr);
                             if (!error) {
                                 response = nlohmann::json::parse(wire);
                             }
                         });
    io_ctx.run();
    return response;
}

mcp::Tool named_tool(std::string name, std::string description = "a tool") {
    mcp::Tool tool;
    tool.name = std::move(name);
    tool.description = std::move(description);
    tool.inputSchema = {{"type", "object"}, {"properties", {{"n", {{"type", "integer"}}}}}};
    return tool;
}

}  // namespace

TEST(ServerToolsList, ListsEachRegisteredToolAsItSerializes) {
    auto server = make_tool_server();
    EXPECT_EQ(list_tools_directly(server)["result"]["tools"], nlohmann::json::array());

    const auto first = named_tool("first");
    server.add_raw_tool(first, raw_result);
    EXPECT_EQ(list_tools_directly(server)["result"]["tools"], nlohmann::json::array({first}));

    // A tool registered after a list is in the next one, after the tools already there.
    auto second = named_tool("second");
    second.outputSchema = nlohmann::json{{"type", "object"}};
    server.add_raw_tool(second, raw_result);
    EXPECT_EQ(list_tools_directly(server)["result"]["tools"], nlohmann::json::array({first, second}));
    EXPECT_EQ(list_tools_directly(server)["result"]["tools"], nlohmann::json::array({first, second}));
}

// Servers that register the same schema share its compiled form and list the tool from it, so each
// must still list the schemas it was given, written as given: 1 and 1.0 are different texts. The
// listing of a page is built apart from the listing of every tool and is checked too.
TEST(ServerToolsList, ListsTheSchemasEachServerWasGiven) {
    const nlohmann::json whole = {{"type", "object"}, {"maxProperties", 1}};
    const nlohmann::json fraction = {{"type", "object"}, {"maxProperties", 1.0}};
    const nlohmann::json output = {{"type", "object"}, {"minProperties", 0}};
    const auto handler = [](const nlohmann::json&) { return nlohmann::json::object(); };
    // Tools are listed by name: "plain", then "raw", then "t".
    const auto listed = [](mcp::Server& server, std::size_t index) {
        return list_tools_directly(server)["result"]["tools"].at(index);
    };

    auto first = make_tool_server();
    auto second = make_tool_server();
    first.add_tool<nlohmann::json, nlohmann::json>("t", "d", whole, handler);
    second.add_tool<nlohmann::json, nlohmann::json>("t", "d", fraction, output, handler);
    second.add_tool("plain", "d", whole, handler);
    EXPECT_EQ(listed(first, 0)["inputSchema"].dump(), whole.dump());
    EXPECT_FALSE(listed(first, 0).contains("outputSchema"));
    EXPECT_EQ(listed(second, 1)["inputSchema"].dump(), fraction.dump());
    EXPECT_EQ(listed(second, 1)["outputSchema"].dump(), output.dump());
    EXPECT_EQ(listed(second, 0)["inputSchema"].dump(), whole.dump());

    auto raw = named_tool("raw");
    raw.outputSchema = output;
    second.add_raw_tool(raw, raw_result);
    second.set_page_size(2);
    const auto page = list_tools_directly(second)["result"];
    ASSERT_TRUE(page.contains("nextCursor")) << page.dump();
    EXPECT_EQ(page["tools"].at(0)["inputSchema"].dump(), whole.dump());
    EXPECT_EQ(page["tools"].at(1)["outputSchema"].dump(), output.dump());
    second.set_page_size(0);
    EXPECT_EQ(listed(second, 1), nlohmann::json(raw));
}

// The listing writes each schema from a text shared between servers, spliced in where a
// placeholder string stands for it. A tool whose own members hold that placeholder text is still
// listed as it serializes.
TEST(ServerToolsList, ToolHoldingThePlaceholderTextIsListedAsItSerializes) {
    auto server = make_tool_server();
    auto input_text = named_tool("input_text", "\x01mcp-input-schema");
    auto output_text = named_tool("output_text");
    output_text.title = "\x01mcp-output-schema";
    output_text.outputSchema = nlohmann::json{{"type", "object"}};
    auto both = named_tool("both", "\x01mcp-input-schema");
    both.title = "\x01mcp-output-schema";
    both.outputSchema = nlohmann::json{{"type", "object"}, {"title", "\x01mcp-input-schema"}};
    for (const auto* tool : {&input_text, &output_text, &both}) {
        server.add_raw_tool(*tool, raw_result);
    }
    EXPECT_EQ(list_tools_directly(server)["result"]["tools"],
              nlohmann::json::array({both, input_text, output_text}));

    auto other = make_tool_server();
    other.add_raw_tool(both, raw_result);
    other.add_raw_tool(named_tool("plain"), raw_result);
    EXPECT_EQ(list_tools_directly(other)["result"]["tools"],
              nlohmann::json::array({both, named_tool("plain")}));
}

namespace {

/// The text of a tools/list answer sent straight to @p server.
std::string list_tools_wire(mcp::Server& server, nlohmann::json params = nlohmann::json::object()) {
    boost::asio::io_context io_ctx;
    std::string answer;
    mcp_test::spawn_then(
        io_ctx,
        server.dispatch_request_direct(
            {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}, {"params", std::move(params)}}),
        [&answer](std::exception_ptr error, std::string wire) {
            EXPECT_EQ(error, nullptr);
            answer = std::move(wire);
        });
    io_ctx.run();
    return answer;
}

/// Schemas whose documents differ only in how a number or a string is written, or in the order
/// their keys were given: each is its own text.
std::vector<nlohmann::json> look_alike_schemas() {
    const auto with = [](const char* key, nlohmann::json value) {
        nlohmann::json schema = {{"type", "object"}};
        schema[key] = std::move(value);
        return schema;
    };
    return {
        with("maxProperties", 1),
        with("maxProperties", 1.0),
        with("maxProperties", std::uint64_t{1}),
        with("const", 0.0),
        with("const", -0.0),
        with("const", -1),
        with("const", std::numeric_limits<std::uint64_t>::max()),
        with("const", 1e300),
        with("title", "h\xc3\xa9llo \xf0\x9f\x98\x80 \"q\" \\ \x01"),
        with("title", "h\\u00e9llo"),
        nlohmann::json::parse(
            R"({"type": "object", "properties": {"z": {"minimum": 2.50}, "é": {}, "a": {}}})"),
    };
}

}  // namespace

// Servers alive at the same time, each with one of several schemas that a looser comparison would
// take for one another, list every tool exactly as the tool serializes, byte for byte, both in a
// listing of every tool and in a listing of one page; no schema text is taken from another server.
TEST(ServerToolsList, ListingIsTheToolsOwnTextForEverySchemaForm) {
    const auto schemas = look_alike_schemas();
    std::vector<std::unique_ptr<mcp::Server>> servers;
    std::vector<std::vector<mcp::Tool>> registered;
    for (int round = 0; round < 2; ++round) {
        for (std::size_t index = 0; index < schemas.size(); ++index) {
            mcp::ServerCapabilities caps;
            caps.tools = mcp::ServerCapabilities::ToolsCapability{};
            auto server =
                std::make_unique<mcp::Server>(mcp::Implementation{"schema-server", "1.0"}, caps);
            auto tool = named_tool("t", "d\xc3\xa9");
            tool.inputSchema = schemas[index];
            auto with_output = named_tool("with_output");
            with_output.outputSchema = schemas[(index + 1) % schemas.size()];
            server->add_raw_tool(tool, raw_result);
            server->add_raw_tool(with_output, raw_result);
            servers.push_back(std::move(server));
            registered.push_back({tool, with_output});
        }
    }
    for (std::size_t index = 0; index < servers.size(); ++index) {
        const auto& tools = registered[index];
        SCOPED_TRACE(tools[0].inputSchema.dump());
        const auto all = list_tools_wire(*servers[index]);
        EXPECT_NE(all.find(R"("tools":[)" + nlohmann::json(tools[0]).dump() + "," +
                           nlohmann::json(tools[1]).dump() + "]"),
                  std::string::npos)
            << all;
        servers[index]->set_page_size(1);
        const auto first_page = list_tools_wire(*servers[index]);
        EXPECT_NE(first_page.find(R"("tools":[)" + nlohmann::json(tools[0]).dump() + "]"),
                  std::string::npos)
            << first_page;
        const auto cursor = nlohmann::json::parse(first_page)["result"]["nextCursor"];
        const auto second_page = list_tools_wire(*servers[index], {{"cursor", cursor}});
        EXPECT_NE(second_page.find(R"("tools":[)" + nlohmann::json(tools[1]).dump() + "]"),
                  std::string::npos)
            << second_page;
    }
}

// Servers alive at once whose tools share one schema, and so its listed text, but differ in any
// other member, a number's spelling in `_meta` included, each list their own tool.
TEST(ServerToolsList, ToolsSharingASchemaListTheirOwnMembers) {
    std::vector<mcp::Tool> variants;
    for (const auto& meta : look_alike_schemas()) {
        auto tool = named_tool("t");
        tool.meta = meta;
        variants.push_back(tool);
    }
    auto titled = named_tool("t");
    titled.title = "T";
    variants.push_back(titled);
    auto annotated = named_tool("t");
    annotated.annotations = mcp::ToolAnnotations{};
    annotated.annotations->readOnlyHint = true;
    variants.push_back(annotated);
    variants.push_back(named_tool("t", "another description"));
    variants.push_back(named_tool("t"));

    std::vector<std::unique_ptr<mcp::Server>> servers;
    for (int round = 0; round < 2; ++round) {
        for (const auto& tool : variants) {
            mcp::ServerCapabilities caps;
            caps.tools = mcp::ServerCapabilities::ToolsCapability{};
            servers.push_back(
                std::make_unique<mcp::Server>(mcp::Implementation{"schema-server", "1.0"}, caps));
            servers.back()->add_raw_tool(tool, raw_result);
        }
    }
    for (std::size_t index = 0; index < servers.size(); ++index) {
        const auto& tool = variants[index % variants.size()];
        const auto wire = list_tools_wire(*servers[index]);
        EXPECT_NE(wire.find(R"("tools":[)" + nlohmann::json(tool).dump() + "]"), std::string::npos)
            << wire;
    }
}

// What servers share for a schema is held only by the servers that registered or listed it: once
// they are gone, nothing keeps the compiled schema, its header annotations or its listed text,
// each of which holds the compiled schema.
TEST(ServerToolsList, SharedSchemaFormsGoWithTheirLastServer) {
    const nlohmann::json schema = {
        {"type", "object"},
        {"properties", {{"region", {{"type", "string"}, {"x-mcp-header", "Region"}}}}},
        {"title", "held only by its servers"}};
    const auto handler = [](const nlohmann::json&) { return nlohmann::json::object(); };
    const auto before = mcp::detail::compiled_schema_cache_live_entries();
    {
        auto first = make_tool_server();
        auto second = make_tool_server();
        for (auto* server : {&first, &second}) {
            server->add_tool<nlohmann::json, nlohmann::json>("t", "d", schema, schema, handler);
            EXPECT_NE(list_tools_wire(*server).find(schema.dump()), std::string::npos);
        }
        EXPECT_EQ(mcp::detail::compiled_schema_cache_live_entries(), before + 1);
    }
    EXPECT_EQ(mcp::detail::compiled_schema_cache_live_entries(), before);

    // A server built after the others are gone compiles, reads and writes the schema again.
    auto again = make_tool_server();
    again.add_tool<nlohmann::json, nlohmann::json>("t", "d", schema, handler);
    EXPECT_NE(list_tools_wire(again).find(schema.dump()), std::string::npos);
    EXPECT_EQ(mcp::detail::compiled_schema_cache_live_entries(), before + 1);
}

// A schema that cannot be written as JSON text fails the listing of its own server every time, and
// never the listing of a server whose schema differs from it.
TEST(ServerToolsList, UnwritableSchemaFailsOnlyItsOwnServer) {
    const nlohmann::json unwritable = {{"type", "object"}, {"title", std::string("bad \xff text")}};
    const nlohmann::json writable = {{"type", "object"}, {"title", "bad text"}};
    auto broken = make_tool_server();
    auto fine = make_tool_server();
    broken.add_raw_tool(tool_with_input(unwritable), raw_result);
    fine.add_raw_tool(tool_with_input(writable), raw_result);
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto failed = nlohmann::json::parse(list_tools_wire(broken));
        ASSERT_TRUE(failed.contains("error")) << failed.dump();
        EXPECT_EQ(failed["error"]["code"], mcp::constants::jsonrpc::g_INTERNAL_ERROR);
        EXPECT_NE(list_tools_wire(fine).find(writable.dump()), std::string::npos);
    }
}

TEST(ServerToolsList, ToolThatCannotBeSerializedFailsEveryList) {
    auto server = make_tool_server();
    server.add_raw_tool(named_tool("plain"), raw_result);
    server.add_raw_tool(named_tool("broken", std::string("\xff\xfe")), raw_result);
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto response = list_tools_directly(server);
        ASSERT_TRUE(response.contains("error")) << response.dump();
        EXPECT_EQ(response["error"]["code"], mcp::constants::jsonrpc::g_INTERNAL_ERROR);
    }

    // A later registration builds the list again, and it still holds the tool.
    server.add_raw_tool(named_tool("later"), raw_result);
    const auto response = list_tools_directly(server);
    ASSERT_TRUE(response.contains("error")) << response.dump();
    EXPECT_EQ(response["error"]["code"], mcp::constants::jsonrpc::g_INTERNAL_ERROR);
}

namespace {

const nlohmann::json& order_schema() {
    static const nlohmann::json schema = nlohmann::json::parse(R"({
        "type": "object",
        "properties": {
            "item": {"type": "string", "minLength": 1},
            "quantity": {"type": "integer", "minimum": 1}
        },
        "required": ["item", "quantity"],
        "additionalProperties": false
    })");
    return schema;
}

mcp::ServerCapabilities tool_capabilities() {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    return caps;
}

}  // namespace

class ServerToolArgsTest : public ServerToolTest {
   protected:
    /// Registers "order" with order_schema(); the handler counts its runs and echoes the arguments.
    void add_order_tool(ServerSetup& setup) {
        setup.server.add_tool("order", "Place an order", order_schema(),
                              [this](const nlohmann::json& arguments) {
                                  ++handler_runs_;
                                  return nlohmann::json{{"ordered", arguments}};
                              });
    }

    int handler_runs_ = 0;
};

TEST_F(ServerToolArgsTest, NonConformingArgumentsGiveAnErrorResultWithoutRunningTheHandler) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_order_tool(setup);

    auto responses = call_tool(setup, "order", {{"item", ""}, {"quantity", 0}, {"extra", true}});

    ASSERT_EQ(responses.size(), 2);
    const auto& result = responses[1].at("result");
    EXPECT_TRUE(result.value("isError", false));
    const auto text = result.at("content").at(0).at("text").get<std::string>();
    EXPECT_EQ(text.rfind("Invalid arguments: ", 0), 0U) << text;
    EXPECT_NE(text.find("/item"), std::string::npos) << text;
    EXPECT_NE(text.find("/quantity"), std::string::npos) << text;
    EXPECT_EQ(handler_runs_, 0);
    EXPECT_EQ(setup.server.tool_validation_stats().argument_rejections, 1U);
}

TEST_F(ServerToolArgsTest, MissingRequiredArgumentIsReported) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_order_tool(setup);

    auto responses = call_tool(setup, "order", {{"item", "tea"}});

    ASSERT_EQ(responses.size(), 2);
    const auto& result = responses[1].at("result");
    EXPECT_TRUE(result.value("isError", false));
    EXPECT_NE(result.at("content").at(0).at("text").get<std::string>().find("quantity"),
              std::string::npos);
    EXPECT_EQ(handler_runs_, 0);
}

// Arguments that are not an object are refused while decoding the request, before validation.
TEST_F(ServerToolArgsTest, ArgumentsThatAreNotAnObjectAreInvalidParams) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_order_tool(setup);

    auto responses = call_tool(setup, "order", nlohmann::json::array({"tea", 2}));

    ASSERT_EQ(responses.size(), 2);
    EXPECT_EQ(responses[1].at("error").at("code"), mcp::constants::jsonrpc::g_INVALID_PARAMS);
    EXPECT_EQ(handler_runs_, 0);
    EXPECT_EQ(setup.server.tool_validation_stats().argument_rejections, 0U);
}

TEST_F(ServerToolArgsTest, ConformingArgumentsReachTheHandler) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_order_tool(setup);

    const nlohmann::json arguments = {{"item", "tea"}, {"quantity", 2}};
    auto responses = call_tool(setup, "order", arguments);

    ASSERT_EQ(responses.size(), 2);
    const auto& result = responses[1].at("result");
    EXPECT_FALSE(result.value("isError", false));
    EXPECT_EQ(handler_runs_, 1);
    EXPECT_EQ(setup.server.tool_validation_stats().argument_rejections, 0U);
}

// Values a lenient implementation might mangle on the way to the validator: integral doubles,
// integers beyond int64, non-ASCII text, nesting within the depth limit, many elements.
TEST_F(ServerToolArgsTest, ValidCorpusIsNeverRejected) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    const auto schema = nlohmann::json::parse(R"({
        "type": "object",
        "properties": {
            "count": {"type": "integer"},
            "big": {"type": "integer", "minimum": 0},
            "ratio": {"type": "number", "exclusiveMaximum": 1},
            "name": {"type": "string", "maxLength": 5, "pattern": "^[^0-9]+$"},
            "tree": {"$ref": "#/$defs/node"},
            "values": {"type": "array", "items": {"type": "number"}, "maxItems": 10000}
        },
        "$defs": {"node": {"type": "object", "properties": {"child": {"$ref": "#/$defs/node"}}}}
    })");
    setup.server.add_tool("corpus", "Accepts the corpus", schema, [this](const nlohmann::json&) {
        ++handler_runs_;
        return nlohmann::json{{"ok", true}};
    });
    nlohmann::json tree = nlohmann::json::object();
    for (int i = 0; i < 30; ++i) {
        tree = {{"child", std::move(tree)}};
    }
    nlohmann::json values = nlohmann::json::array();
    for (int i = 0; i < 10000; ++i) {
        values.push_back(i % 2 == 0 ? nlohmann::json(i) : nlohmann::json(i + 0.25));
    }
    const nlohmann::json arguments = {
        {"count", 3.0},
        {"big", std::numeric_limits<std::uint64_t>::max()},
        {"ratio", 0.999999},
        {"name", "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"},  // five code points, ten bytes
        {"tree", std::move(tree)},
        {"values", std::move(values)},
    };

    auto responses = call_tool(setup, "corpus", arguments);

    ASSERT_EQ(responses.size(), 2);
    const auto& result = responses[1].at("result");
    EXPECT_FALSE(result.value("isError", false)) << result.dump().substr(0, 400);
    EXPECT_EQ(handler_runs_, 1);
}

TEST_F(ServerToolArgsTest, ValidationCanBeTurnedOff) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    setup.server.set_tool_validation({.validate_arguments = false});
    add_order_tool(setup);

    auto responses = call_tool(setup, "order", {{"quantity", "many"}});

    ASSERT_EQ(responses.size(), 2);
    EXPECT_FALSE(responses[1].at("result").value("isError", false));
    EXPECT_EQ(handler_runs_, 1);
    EXPECT_EQ(setup.server.tool_validation_stats().argument_rejections, 0U);
}

// Middleware runs first and sees the call; the check stands in for the handler.
TEST_F(ServerToolArgsTest, MiddlewareSeesARefusedCall) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_order_tool(setup);
    int middleware_runs = 0;
    bool saw_error = false;
    setup.server.use([&](mcp::Context& ctx, const nlohmann::json& params,
                         mcp::TypeErasedHandler next) -> mcp::Task<nlohmann::json> {
        ++middleware_runs;
        auto result = co_await next(ctx, params);
        saw_error = result.value("isError", false);
        co_return result;
    });

    auto responses = call_tool(setup, "order", {{"item", 7}});

    ASSERT_EQ(responses.size(), 2);
    EXPECT_TRUE(responses[1].at("result").value("isError", false));
    EXPECT_EQ(middleware_runs, 1);
    EXPECT_TRUE(saw_error);
    EXPECT_EQ(handler_runs_, 0);
}

class ServerToolOutputTest : public ServerToolTest {
   protected:
    /// Registers "measure" with an output schema requiring a non-negative integer "size"; the tool
    /// returns @p structured as its structuredContent (or an error result when @p error is set).
    static void add_measure_tool(ServerSetup& setup, nlohmann::json structured, bool error = false) {
        mcp::Tool tool;
        tool.name = "measure";
        tool.inputSchema = {{"type", "object"}};
        tool.outputSchema = nlohmann::json::parse(R"({
            "type": "object",
            "properties": {"size": {"type": "integer", "minimum": 0}},
            "required": ["size"]
        })");
        setup.server.add_raw_tool(
            tool, [structured = std::move(structured), error](const nlohmann::json&) -> nlohmann::json {
                auto result = mcp::make_tool_structured_result(structured);
                if (error) {
                    result.isError = true;
                }
                return result;
            });
    }
};

TEST_F(ServerToolOutputTest, NonConformingStructuredContentIsAnInternalError) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_measure_tool(setup, {{"size", -3}});

    auto responses = call_tool(setup, "measure");

    ASSERT_EQ(responses.size(), 2);
    const auto& error = responses[1].at("error");
    EXPECT_EQ(error.at("code"), mcp::constants::jsonrpc::g_INTERNAL_ERROR);
    const auto message = error.at("message").get<std::string>();
    EXPECT_NE(message.find("outputSchema"), std::string::npos) << message;
    EXPECT_NE(message.find("/size"), std::string::npos) << message;
    EXPECT_EQ(setup.server.tool_validation_stats().structured_content_rejections, 1U);
}

// The error names each violation the check finds, at its place in the result.
TEST_F(ServerToolOutputTest, NonConformingStructuredContentNamesEachViolation) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    mcp::Tool tool;
    tool.name = "pair";
    tool.inputSchema = {{"type", "object"}};
    tool.outputSchema = nlohmann::json::parse(R"({
        "type": "object",
        "properties": {"count": {"type": "integer"}, "label": {"type": "string"}}
    })");
    setup.server.add_raw_tool(tool, [](const nlohmann::json&) -> nlohmann::json {
        return mcp::make_tool_structured_result(nlohmann::json{{"count", "three"}, {"label", 3}});
    });

    auto responses = call_tool(setup, "pair");

    ASSERT_EQ(responses.size(), 2U);
    ASSERT_TRUE(responses[1].contains("error")) << responses[1];
    const auto message = responses[1].at("error").at("message").get<std::string>();
    const auto count_at = message.find("/count: ");
    const auto label_at = message.find("/label: ");
    ASSERT_NE(count_at, std::string::npos) << message;
    ASSERT_NE(label_at, std::string::npos) << message;
    EXPECT_NE(message.find("; ", std::min(count_at, label_at)), std::string::npos) << message;
}

TEST_F(ServerToolOutputTest, ConformingStructuredContentIsReturned) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_measure_tool(setup, {{"size", 7}});

    auto responses = call_tool(setup, "measure");

    ASSERT_EQ(responses.size(), 2);
    EXPECT_EQ(responses[1].at("result").at("structuredContent").at("size"), 7);
    EXPECT_EQ(setup.server.tool_validation_stats().structured_content_rejections, 0U);
}

TEST_F(ServerToolOutputTest, ErrorResultsAreNotChecked) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_measure_tool(setup, {{"reason", "disk unavailable"}}, true);

    auto responses = call_tool(setup, "measure");

    ASSERT_EQ(responses.size(), 2);
    EXPECT_TRUE(responses[1].at("result").value("isError", false));
}

// A tool with an outputSchema owes structuredContent in every result that is not an error, so one
// without it fails the call instead of reaching the client as if it conformed.
TEST_F(ServerToolOutputTest, ResultWithoutStructuredContentIsAnInternalError) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    mcp::Tool tool;
    tool.name = "measure";
    tool.inputSchema = {{"type", "object"}};
    tool.outputSchema = nlohmann::json{{"type", "object"}};
    setup.server.add_raw_tool(tool, [](const nlohmann::json&) -> nlohmann::json {
        return mcp::make_tool_text_result("seven");
    });

    auto responses = call_tool(setup, "measure");

    ASSERT_EQ(responses.size(), 2);
    ASSERT_TRUE(responses[1].contains("error")) << responses[1];
    const auto& error = responses[1].at("error");
    EXPECT_EQ(error.at("code"), mcp::constants::jsonrpc::g_INTERNAL_ERROR);
    const auto message = error.at("message").get<std::string>();
    EXPECT_NE(message.find("must return structuredContent"), std::string::npos) << message;
}

TEST_F(ServerToolOutputTest, CheckCanBeTurnedOff) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    setup.server.set_tool_validation({.validate_structured_content = false});
    add_measure_tool(setup, {{"size", "large"}});

    auto responses = call_tool(setup, "measure");

    ASSERT_EQ(responses.size(), 2);
    EXPECT_EQ(responses[1].at("result").at("structuredContent").at("size"), "large");
}

// Typed tools produce structuredContent from the handler's return value; it is checked the same way.
TEST_F(ServerToolOutputTest, TypedToolResultIsChecked) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    setup.server.add_tool<nlohmann::json, nlohmann::json>(
        "typed", "Returns a size", {{"type", "object"}},
        nlohmann::json::parse(R"({"type": "object", "required": ["size"]})"),
        [](const nlohmann::json&) { return nlohmann::json{{"length", 3}}; });

    auto responses = call_tool(setup, "typed");

    ASSERT_EQ(responses.size(), 2);
    EXPECT_EQ(responses[1].at("error").at("code"), mcp::constants::jsonrpc::g_INTERNAL_ERROR);
}

// JSON has no NaN or Infinity, and nlohmann::json writes them as null, so a structured result
// holding one would reach the client as null, which a `number` schema refuses.
TEST_F(ServerToolOutputTest, NonFiniteNumberIsRefused) {
    for (const double value :
         {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
        ServerSetup setup(io_ctx_, tool_capabilities());
        mcp::Tool tool;
        tool.name = "ratio";
        tool.inputSchema = {{"type", "object"}};
        tool.outputSchema = nlohmann::json{{"type", "object"},
                                           {"properties", {{"value", {{"type", "number"}}}}},
                                           {"required", {"value"}}};
        setup.server.add_raw_tool(tool, [value](const nlohmann::json&) -> nlohmann::json {
            return mcp::make_tool_structured_result(nlohmann::json{{"value", value}});
        });

        io_ctx_.restart();
        auto responses = call_tool(setup, "ratio");

        ASSERT_EQ(responses.size(), 2U);
        ASSERT_TRUE(responses[1].contains("error")) << responses[1].dump();
        EXPECT_EQ(responses[1].at("error").at("code"), mcp::constants::jsonrpc::g_INTERNAL_ERROR);
        EXPECT_EQ(setup.server.tool_validation_stats().structured_content_rejections, 1U);
    }
}

class ToolsStructured : public ServerToolTest {
   protected:
    /// Registers a raw tool "emit" that returns @p result as its CallToolResult.
    static void add_emit_tool(ServerSetup& setup, nlohmann::json output_schema, nlohmann::json result) {
        mcp::Tool tool;
        tool.name = "emit";
        tool.inputSchema = {{"type", "object"}};
        if (!output_schema.is_null()) {
            tool.outputSchema = std::move(output_schema);
        }
        setup.server.add_raw_tool(
            tool,
            [result = std::move(result)](const nlohmann::json&) -> nlohmann::json { return result; });
    }

    /// Registers "emit" so it returns make_tool_structured_result(@p structured).
    static void add_helper_tool(ServerSetup& setup, nlohmann::json output_schema,
                                const nlohmann::json& structured) {
        add_emit_tool(setup, std::move(output_schema), mcp::make_tool_structured_result(structured));
    }

    /// Sends one 2026-07-28 tools/call for "emit" and returns the single response.
    nlohmann::json call_modern(ServerSetup& setup) {
        std::vector<nlohmann::json> responses;
        setup.raw_transport->set_on_write([&responses, &setup](std::string_view message) {
            responses.push_back(nlohmann::json::parse(message));
            setup.raw_transport->close();
        });
        setup.raw_transport->enqueue_message(
            make_modern_request("2", "tools/call",
                                {{"name", "emit"}, {"arguments", nlohmann::json::object()}})
                .dump());
        mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
            co_await setup.server.run(setup.transport, io_ctx_.get_executor());
        });
        io_ctx_.run();
        EXPECT_EQ(responses.size(), 1u);
        return responses.empty() ? nlohmann::json() : responses[0];
    }
};

TEST_F(ToolsStructured, AnyJsonValueModern) {
    const std::vector<nlohmann::json> values = {
        nlohmann::json::array({1, 2, 3}),
        nlohmann::json::parse(R"([{"id":"1"},{"id":"2"}])"),
        nlohmann::json(42),
        nlohmann::json("text"),
        nlohmann::json(true),
        nlohmann::json(nullptr),
        nlohmann::json::object({{"answer", 42}}),
    };
    for (const auto& value : values) {
        SCOPED_TRACE(value.dump());
        io_ctx_.restart();
        ServerSetup setup(io_ctx_, tool_capabilities());
        add_helper_tool(setup, nlohmann::json(), value);
        auto response = call_modern(setup);
        ASSERT_TRUE(response.contains("result")) << response;
        ASSERT_TRUE(response["result"].contains("structuredContent")) << response;
        EXPECT_EQ(response["result"]["structuredContent"], value);
        EXPECT_EQ(response["result"]["content"][0]["text"], value.dump());
    }
}

// Before 2026-07-28 structuredContent is an object: a raw result that holds anything else is refused.
TEST_F(ToolsStructured, LegacyNonObjectStillErrors) {
    for (const auto& value : {nlohmann::json::array({1, 2}), nlohmann::json(5), nlohmann::json("s")}) {
        SCOPED_TRACE(value.dump());
        io_ctx_.restart();
        ServerSetup setup(io_ctx_, tool_capabilities());
        add_emit_tool(setup, nlohmann::json(),
                      {{"content", nlohmann::json::array()}, {"structuredContent", value}});
        auto responses = call_tool(setup, "emit");
        ASSERT_EQ(responses.size(), 2u);
        ASSERT_TRUE(responses[1].contains("error")) << responses[1];
        EXPECT_EQ(responses[1]["error"]["code"], mcp::constants::jsonrpc::g_INTERNAL_ERROR);
        EXPECT_EQ(responses[1]["error"]["message"],
                  "CallToolResult structuredContent must be a JSON object")
            << responses[1];
    }
}

TEST_F(ToolsStructured, ObjectByteIdentical) {
    ServerSetup setup(io_ctx_, tool_capabilities());
    add_helper_tool(setup, nlohmann::json(), {{"answer", 42}, {"unit", "m"}});
    auto responses = call_tool(setup, "emit");
    ASSERT_EQ(responses.size(), 2u);
    // Named outside the assertion: MSVC 19.44's traditional preprocessor lexes a raw string in a
    // macro argument as an ordinary one, so a \" inside it starts a string that never ends.
    constexpr std::string_view expected =
        R"({"content":[{"text":"{\"answer\":42,\"unit\":\"m\"}","type":"text"}],)"
        R"("structuredContent":{"answer":42,"unit":"m"}})";
    EXPECT_EQ(responses[1]["result"].dump(), expected);
}

TEST_F(ToolsStructured, OutputSchemaArrayAndScalarValidated) {
    struct Row {
        nlohmann::json schema;
        nlohmann::json good;
        nlohmann::json bad;
    };
    const std::vector<Row> rows = {
        {nlohmann::json::parse(R"({"type":"array","items":{"type":"integer"}})"),
         nlohmann::json::array({1, 2}), nlohmann::json::array({1, "x"})},
        {nlohmann::json::parse(R"({"type":"integer","minimum":0})"), nlohmann::json(3),
         nlohmann::json(-1)},
        {nlohmann::json::parse(R"({"type":"string"})"), nlohmann::json("ok"), nlohmann::json(5)},
    };
    for (const auto& row : rows) {
        SCOPED_TRACE(row.schema.dump());
        {
            io_ctx_.restart();
            ServerSetup setup(io_ctx_, tool_capabilities());
            add_helper_tool(setup, row.schema, row.good);
            auto response = call_modern(setup);
            ASSERT_TRUE(response.contains("result")) << response;
            EXPECT_EQ(response["result"]["structuredContent"], row.good);
            EXPECT_EQ(setup.server.tool_validation_stats().structured_content_rejections, 0U);
        }
        {
            io_ctx_.restart();
            ServerSetup setup(io_ctx_, tool_capabilities());
            add_helper_tool(setup, row.schema, row.bad);
            auto response = call_modern(setup);
            ASSERT_TRUE(response.contains("error")) << response;
            EXPECT_EQ(response["error"]["code"], mcp::constants::jsonrpc::g_INTERNAL_ERROR);
            EXPECT_NE(response["error"]["message"].get<std::string>().find("outputSchema"),
                      std::string::npos);
            EXPECT_EQ(setup.server.tool_validation_stats().structured_content_rejections, 1U);
        }
    }
}

namespace {

/// The answer to @p method with @p params, sent straight to @p server.
nlohmann::json answer_directly(mcp::Server& server, const std::string& method,
                               nlohmann::json params = nlohmann::json::object()) {
    boost::asio::io_context io_ctx;
    nlohmann::json response;
    mcp_test::spawn_then(
        io_ctx,
        server.dispatch_request_direct(
            {{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", std::move(params)}}),
        [&response](std::exception_ptr error, std::string wire) {
            EXPECT_EQ(error, nullptr);
            if (!error) {
                response = nlohmann::json::parse(wire);
            }
        });
    io_ctx.run();
    return response;
}

/// The names of the tools a tools/list answer lists, in order.
std::vector<std::string> names_on(const nlohmann::json& response) {
    std::vector<std::string> names;
    EXPECT_TRUE(response.contains("result")) << response;
    for (const auto& tool :
         response.value("result", nlohmann::json::object()).value("tools", nlohmann::json::array())) {
        names.push_back(tool.at("name").get<std::string>());
    }
    return names;
}

/// The names that a tools/list sent straight to @p server lists, in order.
std::vector<std::string> listed_tool_names(mcp::Server& server) {
    return names_on(list_tools_directly(server));
}

/// Registers a tool named @p name whose result is the text @p text.
void add_text_tool(mcp::Server& server, const std::string& name, const std::string& text) {
    server.add_tool<nlohmann::json, mcp::CallToolResult>(
        name, "Answers with its text", nlohmann::json{{"type", "object"}},
        [text](const nlohmann::json&) { return mcp::make_tool_text_result(text); });
}

}  // namespace

// The changes change_catalog() runs are not seen until it returns, and then all at once.
TEST(ServerCatalog, AChangeIsSeenWhenItReturns) {
    auto server = make_tool_server();
    add_text_tool(server, "old", "old");
    ASSERT_EQ(listed_tool_names(server), std::vector<std::string>{"old"});

    std::vector<std::string> during;
    server.change_catalog([&] {
        server.remove_tool("old");
        add_text_tool(server, "new", "new");
        during = listed_tool_names(server);
    });

    EXPECT_EQ(during, std::vector<std::string>{"old"});
    EXPECT_EQ(listed_tool_names(server), std::vector<std::string>{"new"});
    const auto refused = answer_directly(server, "tools/call",
                                         {{"name", "old"}, {"arguments", nlohmann::json::object()}});
    EXPECT_EQ(refused["error"]["code"], mcp::constants::jsonrpc::g_INVALID_PARAMS) << refused;
}

TEST(ServerCatalog, AChangeThatThrowsChangesNothing) {
    auto server = make_tool_server();
    add_text_tool(server, "kept", "kept");
    ASSERT_EQ(listed_tool_names(server), std::vector<std::string>{"kept"});

    EXPECT_THROW(server.change_catalog([&] {
        server.remove_tool("kept");
        add_text_tool(server, "added", "added");
        throw std::runtime_error("the change fails");
    }),
                 std::runtime_error);

    EXPECT_EQ(listed_tool_names(server), std::vector<std::string>{"kept"});
    // The change's edits are dropped, not published with the next one.
    add_text_tool(server, "later", "later");
    EXPECT_EQ(listed_tool_names(server), (std::vector<std::string>{"kept", "later"}));
}

// Before the server serves, a change that throws also leaves unset the capability its
// registrations implied.
TEST(ServerCatalog, AChangeThatThrowsSetsNoCapability) {
    mcp::Server server(mcp::Implementation{.name = "no-capabilities", .version = "1.0"},
                       mcp::ServerCapabilities{});

    EXPECT_THROW(server.change_catalog([&] {
        add_text_tool(server, "never", "never");
        throw std::runtime_error("the change fails");
    }),
                 std::runtime_error);

    EXPECT_FALSE(server.capabilities().tools.has_value());
}

// A change that throws inside another drops its own edits and keeps those of the enclosing one.
TEST(ServerCatalog, ANestedChangeThatThrowsKeepsTheEnclosingEdits) {
    auto server = make_tool_server();

    server.change_catalog([&] {
        add_text_tool(server, "outer", "outer");
        EXPECT_THROW(server.change_catalog([&] {
            add_text_tool(server, "inner", "inner");
            throw std::runtime_error("the inner change fails");
        }),
                     std::runtime_error);
    });

    EXPECT_EQ(listed_tool_names(server), std::vector<std::string>{"outer"});
}

TEST(ServerCatalog, ARemovalOnItsOwnIsListed) {
    auto server = make_tool_server();
    add_text_tool(server, "kept", "kept");
    add_text_tool(server, "removed", "removed");
    ASSERT_EQ(listed_tool_names(server), (std::vector<std::string>{"kept", "removed"}));

    server.remove_tool("removed");

    EXPECT_EQ(listed_tool_names(server), std::vector<std::string>{"kept"});
}

TEST(ServerCatalog, EachListIsSortedByItsKey) {
    mcp::ServerCapabilities caps;
    caps.tools = mcp::ServerCapabilities::ToolsCapability{};
    caps.prompts = mcp::ServerCapabilities::PromptsCapability{};
    caps.resources = mcp::ServerCapabilities::ResourcesCapability{};
    mcp::Server server(mcp::Implementation{"catalog-server", "1.0"}, caps);
    for (const std::string name : {"b", "a"}) {
        add_text_tool(server, name, name);
        server.add_text_prompt(name, "", {},
                               [](const mcp::Server::PromptArguments&) { return std::string(); });
        server.add_text_resource("mcp://" + name, name, [] { return std::string(); });
        mcp::ResourceTemplate files;
        files.uriTemplate = "mcp://" + name + "/{path}";
        files.name = name;
        server.add_resource_template(files);
    }
    const auto keys = [&server](const std::string& method, const char* list, const char* key) {
        const auto response = answer_directly(server, method);
        EXPECT_TRUE(response.contains("result")) << response;
        std::vector<std::string> found;
        for (const auto& entry :
             response.value("result", nlohmann::json::object()).value(list, nlohmann::json::array())) {
            found.push_back(entry.at(key).get<std::string>());
        }
        return found;
    };

    EXPECT_EQ(keys("tools/list", "tools", "name"), (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(keys("prompts/list", "prompts", "name"), (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(keys("resources/list", "resources", "uri"),
              (std::vector<std::string>{"mcp://a", "mcp://b"}));
    EXPECT_EQ(keys("resources/templates/list", "resourceTemplates", "uriTemplate"),
              (std::vector<std::string>{"mcp://a/{path}", "mcp://b/{path}"}));
}

TEST(ServerCatalog, ARemovalBeforeTheCursorSkipsNoTool) {
    auto server = make_tool_server();
    for (const std::string name : {"t1", "t2", "t3", "t4", "t5"}) {
        add_text_tool(server, name, name);
    }
    server.set_page_size(2);
    const auto first = answer_directly(server, "tools/list");
    ASSERT_EQ(names_on(first), (std::vector<std::string>{"t1", "t2"}));

    server.remove_tool("t1");

    const auto second =
        answer_directly(server, "tools/list", {{"cursor", first["result"]["nextCursor"]}});
    EXPECT_EQ(names_on(second), (std::vector<std::string>{"t3", "t4"}));
}

TEST(ServerCatalog, ACursorPastTheShortenedListEndsTheListing) {
    auto server = make_tool_server();
    for (const std::string name : {"t1", "t2", "t3", "t4"}) {
        add_text_tool(server, name, name);
    }
    server.set_page_size(2);
    const auto first = answer_directly(server, "tools/list");
    ASSERT_EQ(names_on(first), (std::vector<std::string>{"t1", "t2"}));

    server.change_catalog([&server] {
        server.remove_tool("t1");
        server.remove_tool("t2");
        server.remove_tool("t3");
    });

    const auto second =
        answer_directly(server, "tools/list", {{"cursor", first["result"]["nextCursor"]}});
    EXPECT_EQ(names_on(second), std::vector<std::string>{"t4"});
    EXPECT_FALSE(second.value("result", nlohmann::json::object()).contains("nextCursor")) << second;
}

// A request on another thread is answered while a change runs, from the catalog before the change,
// which holds the registrations made before it. The change may wait for that request.
TEST(ServerCatalog, ARequestDoesNotWaitForAChangeOnAnotherThread) {
    auto server = make_tool_server();
    add_text_tool(server, "before", "before");
    (void)answer_directly(server, "ping");

    // Outside the change, so that a request that waits for it ends the test instead of hanging it.
    std::future<std::vector<std::string>> listed;
    bool answered = false;
    server.change_catalog([&] {
        add_text_tool(server, "during", "during");
        listed = std::async(std::launch::async, [&server] { return listed_tool_names(server); });
        answered = listed.wait_for(g_hang_guard) == std::future_status::ready;
    });

    ASSERT_TRUE(answered);
    EXPECT_EQ(listed.get(), std::vector<std::string>{"before"});
    EXPECT_EQ(listed_tool_names(server), (std::vector<std::string>{"before", "during"}));
}

TEST(ServerCatalog, FirstRequestsOnSeveralThreadsSeeTheToolsRegisteredBefore) {
    constexpr int rounds = 20;
    constexpr int threads = 4;
    for (int round = 0; round < rounds; ++round) {
        auto server = make_tool_server();
        add_text_tool(server, "before", "before");
        std::promise<void> go;
        const auto started = go.get_future().share();
        std::vector<std::future<std::vector<std::string>>> listed;
        for (int thread = 0; thread < threads; ++thread) {
            listed.push_back(std::async(std::launch::async, [&server, started] {
                started.wait();
                return listed_tool_names(server);
            }));
        }
        go.set_value();
        for (auto& names : listed) {
            EXPECT_EQ(names.get(), std::vector<std::string>{"before"}) << "round " << round;
        }
    }
}

// A registration on another thread while the first request is served is seen by that request, or
// refused: it never sets a capability the request has already copied.
TEST(ServerCatalog, ARegistrationDuringTheFirstRequestIsSeenOrRefused) {
    constexpr int rounds = 20;
    for (int round = 0; round < rounds; ++round) {
        auto server = make_tool_server();
        std::atomic<bool> go{false};
        bool registered = false;
        std::thread registering([&] {
            while (!go.load()) {
            }
            try {
                server.add_text_prompt(
                    "late", "Registered while the server starts", {},
                    [](const mcp::Server::PromptArguments&) { return std::string("late"); });
                registered = true;
            } catch (const std::logic_error&) {
            }
        });
        go = true;
        const auto initialized =
            answer_directly(server, "initialize", make_initialize_request("1")["params"]);
        registering.join();
        EXPECT_EQ(initialized["result"]["capabilities"].contains("prompts"), registered) << initialized;
    }
}

// A call already running when its tool is replaced finishes with the handler it started with, and
// the next call reaches the new one.
TEST(ServerCatalog, ACallInFlightFinishesWithTheToolItStartedWith) {
    auto server = make_tool_server();
    boost::asio::io_context io_ctx;
    boost::asio::steady_timer gate(io_ctx, std::chrono::steady_clock::time_point::max());
    bool started = false;
    server.add_tool<nlohmann::json, mcp::CallToolResult>(
        "work", "Answers once the gate opens", nlohmann::json{{"type", "object"}},
        [&gate, &started](const nlohmann::json&) -> mcp::Task<mcp::CallToolResult> {
            started = true;
            boost::system::error_code opened;
            co_await gate.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, opened));
            co_return mcp::make_tool_text_result("first");
        });
    nlohmann::json answer;
    mcp_test::spawn_then(io_ctx,
                         server.dispatch_request_direct(
                             {{"jsonrpc", "2.0"},
                              {"id", 1},
                              {"method", "tools/call"},
                              {"params", {{"name", "work"}, {"arguments", nlohmann::json::object()}}}}),
                         [&answer](std::exception_ptr error, std::string wire) {
                             EXPECT_EQ(error, nullptr);
                             if (!error) {
                                 answer = nlohmann::json::parse(wire);
                             }
                         });
    while (!started && io_ctx.run_one() > 0) {
    }
    ASSERT_TRUE(started);

    server.change_catalog([&server] {
        server.remove_tool("work");
        add_text_tool(server, "work", "second");
    });
    gate.cancel();
    io_ctx.run();

    EXPECT_EQ(answer["result"]["content"][0]["text"], "first") << answer;
    const auto next = answer_directly(server, "tools/call",
                                      {{"name", "work"}, {"arguments", nlohmann::json::object()}});
    EXPECT_EQ(next["result"]["content"][0]["text"], "second") << next;
}

TEST(ServerCatalog, PromptsResourcesAndTemplatesAreRemoved) {
    mcp::ServerCapabilities caps;
    caps.prompts = mcp::ServerCapabilities::PromptsCapability{};
    caps.resources = mcp::ServerCapabilities::ResourcesCapability{};
    mcp::Server server(mcp::Implementation{"catalog-server", "1.0"}, caps);
    server.add_text_prompt("greeting", "Greets", {},
                           [](const mcp::Server::PromptArguments&) { return std::string("hi"); });
    server.add_text_resource("mcp://notes", "notes", [] { return std::string("text"); });
    mcp::ResourceTemplate files;
    files.uriTemplate = "file:///{path}";
    files.name = "files";
    server.add_resource_template(files);
    ASSERT_EQ(answer_directly(server, "prompts/list")["result"]["prompts"].size(), 1U);

    server.change_catalog([&server] {
        server.remove_prompt("greeting");
        server.remove_resource("mcp://notes");
        server.remove_resource_template("file:///{path}");
    });

    EXPECT_EQ(answer_directly(server, "prompts/list")["result"]["prompts"], nlohmann::json::array());
    EXPECT_EQ(answer_directly(server, "resources/list")["result"]["resources"],
              nlohmann::json::array());
    EXPECT_EQ(answer_directly(server, "resources/templates/list")["result"]["resourceTemplates"],
              nlohmann::json::array());
    EXPECT_THROW(server.remove_prompt("greeting"), std::invalid_argument);
    EXPECT_THROW(server.remove_resource("mcp://notes"), std::invalid_argument);
    EXPECT_THROW(server.remove_resource_template("file:///{path}"), std::invalid_argument);
    EXPECT_THROW(server.remove_tool("never-registered"), std::invalid_argument);
}

// Clients that initialized hold the capabilities already, so once the server serves, a registration
// that would set one is refused.
TEST(ServerCatalog, AServerThatServesRegistersOnlyWhatItDeclares) {
    auto server = make_tool_server();
    ASSERT_EQ(listed_tool_names(server), std::vector<std::string>{});

    EXPECT_THROW(
        server.add_text_prompt("late", "Too late", {},
                               [](const mcp::Server::PromptArguments&) { return std::string("x"); }),
        std::logic_error);

    EXPECT_FALSE(server.capabilities().prompts.has_value());
    add_text_tool(server, "declared", "ok");
    EXPECT_EQ(listed_tool_names(server), std::vector<std::string>{"declared"});
}

// Lists made while another thread swaps the catalog see one whole catalog or the other.
TEST(ServerCatalog, ListsDuringChangesSeeWholeCatalogs) {
    auto server = make_tool_server();
    add_text_tool(server, "a1", "a");
    add_text_tool(server, "a2", "a");
    ASSERT_EQ(listed_tool_names(server).size(), 2U);
    const std::vector<std::string> first{"a1", "a2"};
    const std::vector<std::string> second{"b1", "b2"};
    constexpr int rounds = 200;

    std::atomic<bool> done{false};
    std::thread changer([&server, &done] {
        for (int round = 0; round < rounds; ++round) {
            const bool to_second = round % 2 == 0;
            server.change_catalog([&server, to_second] {
                const char* from = to_second ? "a" : "b";
                const char* to = to_second ? "b" : "a";
                server.remove_tool(std::string(from) + "1");
                server.remove_tool(std::string(from) + "2");
                add_text_tool(server, std::string(to) + "1", to);
                add_text_tool(server, std::string(to) + "2", to);
            });
        }
        done = true;
    });
    int lists = 0;
    while (!done.load() || lists == 0) {
        const auto names = listed_tool_names(server);
        ASSERT_TRUE(names == first || names == second) << ::testing::PrintToString(names);
        ++lists;
    }
    changer.join();
}

}  // namespace server_tool_test
