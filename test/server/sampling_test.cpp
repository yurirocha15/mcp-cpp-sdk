#include "support/test_utils.hpp"

#include "mcp/core/async.hpp"
#include "mcp/server/server.hpp"
#include "support/spawn.hpp"

#include <gtest/gtest.h>

#include <algorithm>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <chrono>
#include <functional>
#include <mcp/core/constants.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sampling_test {

namespace {

struct EchoInput {
    std::string text;
};

inline void to_json(nlohmann::json& json_obj, const EchoInput& input) {
    json_obj = nlohmann::json{{"text", input.text}};
}

inline void from_json(const nlohmann::json& json_obj, EchoInput& input) {
    json_obj.at("text").get_to(input.text);
}

}  // namespace

class SamplingTest : public ::testing::Test {
   protected:
    boost::asio::io_context io_ctx_;
};

TEST_F(SamplingTest, HandlerCallsSampleLlmAndReceivesResult) {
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

    server.add_tool<EchoInput, mcp::CallToolResult>(
        "ask_llm", "Asks the LLM via sampling",
        nlohmann::json{{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}}},
        [](mcp::Context& ctx, EchoInput input) -> mcp::Task<mcp::CallToolResult> {
            mcp::CreateMessageRequestParams sample_req;
            mcp::SamplingMessage msg;
            msg.role = mcp::Role::eUser;
            mcp::TextContent tc;
            tc.text = input.text;
            msg.content = tc;
            sample_req.messages.push_back(std::move(msg));
            sample_req.maxTokens = 100;

            auto sample_result = co_await ctx.sample_llm(std::move(sample_req));

            mcp::CallToolResult tool_result;
            mcp::TextContent result_content;
            if (sample_result.content.index() != 0) {
                throw std::runtime_error("Expected single content block");
            }
            auto& content_block = std::get<0>(sample_result.content);
            if (content_block.index() != 0) {  // TextContent is index 0 in ContentBlock
                throw std::runtime_error("Expected TextContent");
            }
            auto& result_content_block = std::get<mcp::TextContent>(content_block);
            result_content.text = result_content_block.text;
            tool_result.content.push_back(std::move(result_content));
            co_return tool_result;
        });

    int write_count = 0;
    std::vector<std::string> written_messages;
    raw_transport->set_on_write([&write_count, &written_messages, raw_transport](std::string_view msg) {
        try {
            auto json_msg = nlohmann::json::parse(msg);
            if (json_msg.value("id", "") == "initialize") {
                return;
            }

            ++write_count;
            written_messages.emplace_back(msg);

            if (json_msg.contains("method") && json_msg["method"] == "sampling/createMessage") {
                auto request_id = json_msg["id"].get<std::string>();
                mcp::CreateMessageResult sample_result;
                sample_result.role = mcp::Role::eAssistant;
                mcp::TextContent tc;
                tc.text = "LLM says hello";
                sample_result.content = tc;
                sample_result.model = "test-model";

                nlohmann::json response_json;
                response_json["jsonrpc"] = "2.0";
                response_json["id"] = request_id;
                nlohmann::json result_val = std::move(sample_result);
                response_json["result"] = std::move(result_val);

                raw_transport->enqueue_message(response_json.dump());
            } else if ((json_msg.contains("result") || json_msg.contains("error")) &&
                       !json_msg.contains("method")) {
                raw_transport->close();
            }
        } catch (...) {
            raw_transport->close();
        }
    });

    nlohmann::json tools_call_request;
    tools_call_request["jsonrpc"] = "2.0";
    tools_call_request["id"] = "req-1";
    tools_call_request["method"] = "tools/call";
    tools_call_request["params"] = {{"name", "ask_llm"}, {"arguments", {{"text", "hello"}}}};

    raw_transport->enqueue_message(
        make_initialize_request("initialize", {{"sampling", nlohmann::json::object()}}).dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());
    raw_transport->enqueue_message(tools_call_request.dump());

    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });

    io_ctx_.run();

    ASSERT_GE(write_count, 2);

    auto sampling_req = nlohmann::json::parse(written_messages[0]);
    EXPECT_EQ(sampling_req["method"], "sampling/createMessage");
    ASSERT_TRUE(sampling_req.contains("params"));
    EXPECT_EQ(sampling_req["params"]["maxTokens"], 100);

    auto tool_response = nlohmann::json::parse(written_messages[1]);
    EXPECT_EQ(tool_response["id"], "req-1");
    ASSERT_TRUE(tool_response.contains("result"));
    auto content_arr = tool_response["result"]["content"];
    ASSERT_FALSE(content_arr.empty());
    EXPECT_EQ(content_arr[0]["text"], "LLM says hello");
}

// sampling.mdx: servers "SHOULD NOT use [thisServer or allServers] unless the client declares
// sampling.context capability". A legacy session reads the capability from initialize.
TEST_F(SamplingTest, SamplingWithContextNeedsTheClientToDeclareIt) {
    const auto run_with = [](const nlohmann::json& capabilities) {
        boost::asio::io_context io;
        auto transport = std::make_shared<ScriptedTransport>(io.get_executor());
        auto* raw_transport = transport.get();
        mcp::Server server("test-server", "1.0");
        server.add_tool<nlohmann::json, nlohmann::json>(
            "ask_with_context", "Asks the LLM with the server's context",
            nlohmann::json{{"type", "object"}},
            [](mcp::Context& ctx, nlohmann::json) -> mcp::Task<nlohmann::json> {
                mcp::CreateMessageRequestParams request;
                request.maxTokens = 10;
                request.includeContext = "allServers";
                const auto result = co_await ctx.sample_llm(request);
                co_return nlohmann::json{{"model", result.model}};
            });
        std::vector<nlohmann::json> written;
        raw_transport->set_on_write([&written, raw_transport](std::string_view text) {
            auto message = nlohmann::json::parse(text);
            if (message.value("id", "") == "initialize") {
                return;
            }
            written.push_back(message);
            if (message.value("method", "") == "sampling/createMessage") {
                raw_transport->enqueue_message(nlohmann::json{
                    {"jsonrpc", "2.0"},
                    {"id", message["id"]},
                    {"result",
                     {{"role", "assistant"},
                      {"content", {{"type", "text"}, {"text", "ok"}}},
                      {"model", "test-model"}}}}.dump());
            } else if (message.contains("result") || message.contains("error")) {
                raw_transport->close();
            }
        });
        auto initialize = make_initialize_request("initialize");
        initialize["params"]["capabilities"] = capabilities;
        raw_transport->enqueue_message(initialize.dump());
        raw_transport->enqueue_message(make_initialized_notification().dump());
        raw_transport->enqueue_message(nlohmann::json{
            {"jsonrpc", "2.0"},
            {"id", "req-1"},
            {"method", "tools/call"},
            {"params", {{"name", "ask_with_context"}, {"arguments", nlohmann::json::object()}}}}
                                           .dump());
        mcp_test::spawn_detached(
            io, [&]() -> mcp::Task<void> { co_await server.run(transport, io.get_executor()); });
        io.run_for(std::chrono::seconds(10));
        return written;
    };

    const auto refused = run_with(nlohmann::json{{"sampling", nlohmann::json::object()}});
    ASSERT_EQ(refused.size(), 1U);
    EXPECT_EQ(refused[0]["id"], "req-1");
    EXPECT_TRUE(refused[0]["result"].value("isError", false)) << refused[0];
    EXPECT_NE(refused[0].dump().find("sampling.context"), std::string::npos) << refused[0];

    const auto asked = run_with(nlohmann::json{{"sampling", {{"context", nlohmann::json::object()}}}});
    ASSERT_EQ(asked.size(), 2U);
    EXPECT_EQ(asked[0]["method"], "sampling/createMessage");
    EXPECT_EQ(asked[0]["params"]["includeContext"], "allServers");
    EXPECT_EQ(asked[1]["result"]["structuredContent"]["model"], "test-model") << asked[1];
}

TEST_F(SamplingTest, SampleLlmWithoutSenderThrows) {
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* raw_transport = transport.get();

    mcp::Context ctx(*raw_transport);

    bool threw = false;
    mcp_test::spawn_detached(io_ctx_, [&]() -> mcp::Task<void> {
        try {
            mcp::CreateMessageRequestParams req;
            req.maxTokens = 10;
            co_await ctx.sample_llm(std::move(req));
        } catch (const std::runtime_error&) {
            threw = true;
        }
        raw_transport->close();
    });

    io_ctx_.run();
    EXPECT_TRUE(threw);
}

TEST_F(SamplingTest, SamplingResponseWithToolUseContent) {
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

    std::string received_tool_name;
    std::string received_tool_id;
    nlohmann::json received_tool_input;

    server.add_tool<EchoInput, mcp::CallToolResult>(
        "ask_with_tools", "Asks the LLM and expects tool use",
        nlohmann::json{{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}}},
        [&](mcp::Context& ctx, EchoInput input) -> mcp::Task<mcp::CallToolResult> {
            mcp::CreateMessageRequestParams sample_req;
            mcp::SamplingMessage msg;
            msg.role = mcp::Role::eUser;
            mcp::TextContent tc;
            tc.text = input.text;
            msg.content = tc;
            sample_req.messages.push_back(std::move(msg));
            sample_req.maxTokens = 100;

            auto sample_result = co_await ctx.sample_llm(std::move(sample_req));

            if (sample_result.content.index() != 0) {
                throw std::runtime_error("Expected single content block");
            }
            auto& content_block = std::get<0>(sample_result.content);
            if (content_block.index() != 5) {  // ToolUseContent is index 5 in ContentBlock
                throw std::runtime_error("Expected ToolUseContent");
            }
            auto& tool_use = std::get<mcp::ToolUseContent>(content_block);
            received_tool_name = tool_use.name;
            received_tool_id = tool_use.id;
            received_tool_input = tool_use.input;

            mcp::CallToolResult tool_result;
            mcp::TextContent result_content;
            result_content.text = "tool_use received: " + tool_use.name;
            tool_result.content.push_back(std::move(result_content));
            co_return tool_result;
        });

    raw_transport->set_on_write([raw_transport](std::string_view msg) {
        try {
            auto json_msg = nlohmann::json::parse(msg);
            if (json_msg.value("id", "") == "initialize") {
                return;
            }

            if (json_msg.contains("method") && json_msg["method"] == "sampling/createMessage") {
                auto request_id = json_msg["id"].get<std::string>();
                mcp::CreateMessageResult sample_result;
                sample_result.role = mcp::Role::eAssistant;
                mcp::ToolUseContent tuc;
                tuc.id = "call-123";
                tuc.name = "get_weather";
                tuc.input = {{"location", "Tokyo"}};
                sample_result.content = tuc;
                sample_result.model = "test-model";

                nlohmann::json response_json;
                response_json["jsonrpc"] = "2.0";
                response_json["id"] = request_id;
                nlohmann::json result_val = std::move(sample_result);
                response_json["result"] = std::move(result_val);

                raw_transport->enqueue_message(response_json.dump());
            } else if ((json_msg.contains("result") || json_msg.contains("error")) &&
                       !json_msg.contains("method")) {
                raw_transport->close();
            }
        } catch (...) {
            raw_transport->close();
        }
    });

    nlohmann::json tools_call_request;
    tools_call_request["jsonrpc"] = "2.0";
    tools_call_request["id"] = "req-tool-use";
    tools_call_request["method"] = "tools/call";
    tools_call_request["params"] = {{"name", "ask_with_tools"}, {"arguments", {{"text", "weather"}}}};

    raw_transport->enqueue_message(
        make_initialize_request("initialize", {{"sampling", nlohmann::json::object()}}).dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());
    raw_transport->enqueue_message(tools_call_request.dump());

    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });

    io_ctx_.run();

    EXPECT_EQ(received_tool_name, "get_weather");
    EXPECT_EQ(received_tool_id, "call-123");
    EXPECT_EQ(received_tool_input, nlohmann::json({{"location", "Tokyo"}}));
}

TEST_F(SamplingTest, SamplingResponseWithToolResultContent) {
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

    std::string received_tool_use_id;
    bool received_is_error = true;
    std::string received_content_text;

    server.add_tool<EchoInput, mcp::CallToolResult>(
        "ask_tool_result", "Expects tool result content",
        nlohmann::json{{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}}},
        [&](mcp::Context& ctx, EchoInput input) -> mcp::Task<mcp::CallToolResult> {
            mcp::CreateMessageRequestParams sample_req;
            mcp::SamplingMessage msg;
            msg.role = mcp::Role::eUser;
            mcp::TextContent tc;
            tc.text = input.text;
            msg.content = tc;
            sample_req.messages.push_back(std::move(msg));
            sample_req.maxTokens = 100;

            auto sample_result = co_await ctx.sample_llm(std::move(sample_req));

            if (sample_result.content.index() != 0) {
                throw std::runtime_error("Expected single content block");
            }
            auto& content_block = std::get<0>(sample_result.content);
            if (content_block.index() != 6) {  // ToolResultContent is index 6 in ContentBlock
                throw std::runtime_error("Expected ToolResultContent");
            }
            auto& tool_result = std::get<mcp::ToolResultContent>(content_block);
            received_tool_use_id = tool_result.toolUseId;
            received_is_error = tool_result.isError.value_or(true);
            if (!tool_result.content.empty()) {
                received_content_text = tool_result.content[0]["text"].get<std::string>();
            }

            mcp::CallToolResult result;
            mcp::TextContent result_content;
            result_content.text = "tool_result received";
            result.content.push_back(std::move(result_content));
            co_return result;
        });

    raw_transport->set_on_write([raw_transport](std::string_view msg) {
        try {
            auto json_msg = nlohmann::json::parse(msg);
            if (json_msg.value("id", "") == "initialize") {
                return;
            }

            if (json_msg.contains("method") && json_msg["method"] == "sampling/createMessage") {
                auto request_id = json_msg["id"].get<std::string>();
                mcp::CreateMessageResult sample_result;
                sample_result.role = mcp::Role::eAssistant;
                mcp::ToolResultContent trc;
                trc.toolUseId = "call-456";
                mcp::TextContent inner_tc;
                inner_tc.text = "Weather in Tokyo: 22 degrees";
                trc.content.push_back(nlohmann::json(inner_tc));
                trc.isError = false;
                sample_result.content = trc;
                sample_result.model = "test-model";

                nlohmann::json response_json;
                response_json["jsonrpc"] = "2.0";
                response_json["id"] = request_id;
                nlohmann::json result_val = std::move(sample_result);
                response_json["result"] = std::move(result_val);

                raw_transport->enqueue_message(response_json.dump());
            } else if ((json_msg.contains("result") || json_msg.contains("error")) &&
                       !json_msg.contains("method")) {
                raw_transport->close();
            }
        } catch (...) {
            raw_transport->close();
        }
    });

    nlohmann::json tools_call_request;
    tools_call_request["jsonrpc"] = "2.0";
    tools_call_request["id"] = "req-tool-result";
    tools_call_request["method"] = "tools/call";
    tools_call_request["params"] = {{"name", "ask_tool_result"}, {"arguments", {{"text", "result"}}}};

    raw_transport->enqueue_message(
        make_initialize_request("initialize", {{"sampling", nlohmann::json::object()}}).dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());
    raw_transport->enqueue_message(tools_call_request.dump());

    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });

    io_ctx_.run();

    EXPECT_EQ(received_tool_use_id, "call-456");
    EXPECT_FALSE(received_is_error);
    EXPECT_EQ(received_content_text, "Weather in Tokyo: 22 degrees");
}

TEST_F(SamplingTest, ToolUseContentRoundtripSerialization) {
    mcp::ToolUseContent original;
    original.id = "call-789";
    original.name = "search";
    original.input = {{"query", "test"}, {"limit", 10}};

    nlohmann::json serialized = original;
    EXPECT_EQ(serialized["type"], "tool_use");
    EXPECT_EQ(serialized["id"], "call-789");
    EXPECT_EQ(serialized["name"], "search");
    EXPECT_EQ(serialized["input"]["query"], "test");
    EXPECT_EQ(serialized["input"]["limit"], 10);

    mcp::SamplingMessageContentBlock block = original;
    nlohmann::json block_json = block;
    EXPECT_EQ(block_json["type"], "tool_use");

    mcp::SamplingMessageContentBlock deserialized;
    from_json(block_json, deserialized);
    auto& recovered = std::get<mcp::ToolUseContent>(deserialized);
    EXPECT_EQ(recovered.id, "call-789");
    EXPECT_EQ(recovered.name, "search");
    EXPECT_EQ(recovered.input, original.input);
}

TEST_F(SamplingTest, ToolResultContentRoundtripSerialization) {
    mcp::ToolResultContent original;
    original.toolUseId = "call-789";
    mcp::TextContent inner;
    inner.text = "result text";
    original.content.push_back(nlohmann::json(inner));
    original.isError = false;

    nlohmann::json serialized = original;
    EXPECT_EQ(serialized["type"], "tool_result");
    EXPECT_EQ(serialized["toolUseId"], "call-789");
    EXPECT_FALSE(serialized["isError"].get<bool>());
    EXPECT_EQ(serialized["content"][0]["text"], "result text");

    mcp::SamplingMessageContentBlock block = original;
    nlohmann::json block_json = block;
    EXPECT_EQ(block_json["type"], "tool_result");

    mcp::SamplingMessageContentBlock deserialized;
    from_json(block_json, deserialized);
    auto& recovered = std::get<mcp::ToolResultContent>(deserialized);
    EXPECT_EQ(recovered.toolUseId, "call-789");
    EXPECT_FALSE(recovered.isError.value());
    ASSERT_EQ(recovered.content.size(), 1);
    EXPECT_EQ(recovered.content[0]["type"], "text");
    EXPECT_EQ(recovered.content[0]["text"], "result text");
}

TEST_F(SamplingTest, SampleLlmErrorResponseThrows) {
    auto transport = std::make_shared<ScriptedTransport>(io_ctx_.get_executor());
    auto* raw_transport = transport.get();

    mcp::Implementation server_info;
    server_info.name = "test-server";
    server_info.version = "1.0";

    mcp::Server server(std::move(server_info), mcp::ServerCapabilities{});

    bool handler_threw = false;

    server.add_tool<EchoInput, mcp::CallToolResult>(
        "fail_tool", "Tool that gets an error from sampling", nlohmann::json{{"type", "object"}},
        [&handler_threw](mcp::Context& ctx, EchoInput /*input*/) -> mcp::Task<mcp::CallToolResult> {
            mcp::CreateMessageRequestParams sample_req;
            sample_req.maxTokens = 10;

            try {
                co_await ctx.sample_llm(std::move(sample_req));
            } catch (const std::runtime_error&) {
                handler_threw = true;
            }

            mcp::CallToolResult result;
            mcp::TextContent tc;
            tc.text = "recovered";
            result.content.push_back(std::move(tc));
            co_return result;
        });

    std::vector<std::string> written_messages;
    raw_transport->set_on_write([&written_messages, raw_transport](std::string_view msg) {
        try {
            auto json_msg = nlohmann::json::parse(msg);
            if (json_msg.value("id", "") == "initialize") {
                return;
            }

            written_messages.emplace_back(msg);

            if (json_msg.contains("method") && json_msg["method"] == "sampling/createMessage") {
                auto request_id = json_msg["id"].get<std::string>();

                nlohmann::json error_response;
                error_response["jsonrpc"] = "2.0";
                error_response["id"] = request_id;
                error_response["error"] = {{"code", mcp::constants::jsonrpc::g_INVALID_REQUEST},
                                           {"message", "sampling denied"}};

                raw_transport->enqueue_message(error_response.dump());
            } else if ((json_msg.contains("result") || json_msg.contains("error")) &&
                       !json_msg.contains("method")) {
                raw_transport->close();
            }
        } catch (...) {
            raw_transport->close();
        }
    });

    nlohmann::json tools_call_request;
    tools_call_request["jsonrpc"] = "2.0";
    tools_call_request["id"] = "req-2";
    tools_call_request["method"] = "tools/call";
    tools_call_request["params"] = {{"name", "fail_tool"}, {"arguments", {{"text", "test"}}}};

    raw_transport->enqueue_message(
        make_initialize_request("initialize", {{"sampling", nlohmann::json::object()}}).dump());
    raw_transport->enqueue_message(make_initialized_notification().dump());
    raw_transport->enqueue_message(tools_call_request.dump());

    mcp_test::spawn_detached(
        io_ctx_, [&]() -> mcp::Task<void> { co_await server.run(transport, io_ctx_.get_executor()); });

    io_ctx_.run();

    EXPECT_TRUE(handler_threw);
    // The error the handler caught is the client's answer, not a refusal before sending.
    EXPECT_EQ(std::ranges::count_if(written_messages,
                                    [](const std::string& w) {
                                        return nlohmann::json::parse(w).value("method", "") ==
                                               "sampling/createMessage";
                                    }),
              1);

    bool found_result = false;
    for (const auto& w : written_messages) {
        auto parsed = nlohmann::json::parse(w);
        if (parsed.contains("result") && parsed.value("id", "") == "req-2") {
            EXPECT_EQ(parsed["result"]["content"][0]["text"], "recovered");
            found_result = true;
        }
    }
    EXPECT_TRUE(found_result);
}

}  // namespace sampling_test
