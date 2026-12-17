// A server made through the C interface (mcp/c/mcp.h), with C++ clients as its peers.

#include "support/c_api.hpp"
#include "support/hang_guard.hpp"
#include "support/test_utils.hpp"

#include "mcp/c/mcp.h"
#include "mcp/client/client.hpp"
#include "mcp/core/constants.hpp"
#include "mcp/transport/http_client.hpp"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace c_api_server_test {

namespace jsonrpc = mcp::constants::jsonrpc;

namespace {

using c_api_test::accepted;
using c_api_test::answer_when;
using c_api_test::answer_with;
using c_api_test::Asked;
using c_api_test::Body;
using c_api_test::client_options;
using c_api_test::CServer;
using c_api_test::g_max_json_depth;
using c_api_test::g_not_utf8;
using c_api_test::Guarded;
using c_api_test::nested_json;
using c_api_test::Signal;
using nlohmann::json;

/// The text of the content block @p index of @p result.
std::string text_at(const mcp::CallToolResult& result, std::size_t index) {
    if (index >= result.content.size()) {
        return "(no such block)";
    }
    const auto* text = std::get_if<mcp::TextContent>(&result.content[index]);
    return text != nullptr ? text->text : "(not text)";
}

/// A tool that asks the name form, records what came back and then answers "went on".
Body asking(Guarded<Asked>& asked) {
    return [&asked](mcp_ctx* ctx, const std::string&) {
        asked.set(c_api_test::ask(ctx));
        mcp_ctx_add_text(ctx, "went on");
    };
}

/// A client of @p server that sends @p token as its bearer token and @p origin as its Origin.
std::unique_ptr<mcp::Client> client_with(const CServer& server, const std::string& token,
                                         const std::string& origin) {
    mcp::HttpEndpointOptions endpoint;
    endpoint.configure = [token, origin](mcp::HttpClientTransport& http) {
        if (!token.empty()) {
            http.set_bearer_token_provider([token] { return token; });
        }
        if (!origin.empty()) {
            http.set_custom_headers({{"Origin", origin}});
        }
    };
    return std::make_unique<mcp::Client>(mcp::Endpoint::http(server.url(), std::move(endpoint)),
                                         client_options(false));
}

/// The HTTP status a connection of @p client is refused with, or nothing when it connects.
std::optional<unsigned> refused_status(mcp::Client& client) {
    try {
        client.sync().connect("cpp-client", "1.0");
    } catch (const mcp::McpError& error) {
        return error.data() ? error.data()->value("httpStatus", 0U) : 0U;
    }
    return std::nullopt;
}

class CApiServerEraTest : public ::testing::TestWithParam<bool> {
   protected:
    [[nodiscard]] static bool modern() { return GetParam(); }
};

}  // namespace

TEST(CApiServerTest, AToolSchemaThatIsNotJsonIsRefused) {
    CServer server;
    Body body = [](mcp_ctx*, const std::string&) {};
    EXPECT_EQ(
        mcp_server_add_tool(server.get(), "tool", nullptr, "{not json", c_api_test::run_body, &body),
        MCP_INVALID_ARGUMENT);
    EXPECT_NE(std::string(mcp_last_error_message()).find("input_schema_json is not JSON"),
              std::string::npos)
        << mcp_last_error_message();
}

// The message of a refused JSON argument quotes it with '?' for each byte that is not UTF-8, so it
// can be given back to the SDK, as a program that reports its failures does.
TEST(CApiServerTest, TheLastErrorOfJsonThatIsNotUtf8IsUtf8) {
    CServer server;
    Body body = [](mcp_ctx*, const std::string&) {};
    const std::string schema = std::string(R"({"type":")") + g_not_utf8 + R"("})";
    EXPECT_EQ(
        mcp_server_add_tool(server.get(), "tool", nullptr, schema.c_str(), c_api_test::run_body, &body),
        MCP_INVALID_ARGUMENT);
    const std::string message = mcp_last_error_message();
    EXPECT_EQ(mcp_server_add_tool(server.get(), "reported", message.c_str(), R"({"type":"object"})",
                                  c_api_test::run_body, &body),
              MCP_OK)
        << mcp_last_error_message();
}

TEST(CApiServerTest, AToolSchemaThatIsNotAnObjectSchemaIsRefused) {
    CServer server;
    Body body = [](mcp_ctx*, const std::string&) {};
    EXPECT_EQ(mcp_server_add_tool(server.get(), "tool", nullptr, R"({"type":"string"})",
                                  c_api_test::run_body, &body),
              MCP_INVALID_ARGUMENT);
}

TEST(CApiServerTest, StringsThatAreNotUtf8AreRefused) {
    mcp_server* refused = nullptr;
    EXPECT_EQ(mcp_server_create(g_not_utf8, "1.0", &refused), MCP_INVALID_ARGUMENT);
    EXPECT_STREQ(mcp_last_error_message(), "name is not valid UTF-8");
    EXPECT_EQ(mcp_server_create("c-server", g_not_utf8, &refused), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(refused, nullptr);

    CServer server;
    Body body = [](mcp_ctx*, const std::string&) {};
    const char* const schema = R"({"type":"object"})";
    const char* const origins[] = {g_not_utf8};
    const auto run = c_api_test::run_body;
    EXPECT_EQ(mcp_server_add_tool(server.get(), g_not_utf8, nullptr, schema, run, &body),
              MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_server_add_tool(server.get(), "tool", g_not_utf8, schema, run, &body),
              MCP_INVALID_ARGUMENT);
    EXPECT_STREQ(mcp_last_error_message(), "description is not valid UTF-8");
    EXPECT_EQ(mcp_server_add_text_resource(server.get(), g_not_utf8, "notes", nullptr, run, &body),
              MCP_INVALID_ARGUMENT);
    EXPECT_EQ(
        mcp_server_add_text_resource(server.get(), "test://notes", g_not_utf8, nullptr, run, &body),
        MCP_INVALID_ARGUMENT);
    EXPECT_EQ(
        mcp_server_add_text_resource(server.get(), "test://notes", "notes", g_not_utf8, run, &body),
        MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_server_add_text_prompt(server.get(), g_not_utf8, nullptr, nullptr, run, &body),
              MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_server_add_text_prompt(server.get(), "greet", g_not_utf8, nullptr, run, &body),
              MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_server_set_allowed_origins(server.get(), origins, 1), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_server_notify_resource_updated(server.get(), g_not_utf8), MCP_INVALID_ARGUMENT);
}

TEST(CApiServerTest, JsonNestedDeeperThanTheLimitIsRefused) {
    CServer server;
    Body body = [](mcp_ctx*, const std::string&) {};
    const std::string arguments =
        R"([{"name":"who","more":)" + nested_json(g_max_json_depth - 1) + "}]";
    EXPECT_EQ(mcp_server_add_text_prompt(server.get(), "deep", nullptr, arguments.c_str(),
                                         c_api_test::run_body, &body),
              MCP_INVALID_ARGUMENT);
    EXPECT_NE(std::string(mcp_last_error_message()).find("arguments_json"), std::string::npos)
        << mcp_last_error_message();

    const std::string deepest = nested_json(g_max_json_depth);
    Guarded<std::vector<mcp_status>> statuses;
    server.add_tool("structured", [&](mcp_ctx* ctx, const std::string&) {
        statuses.set({
            mcp_ctx_set_structured(ctx, nested_json(g_max_json_depth + 1).c_str()),
            mcp_ctx_set_structured(ctx, deepest.c_str()),
        });
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.sync().connect("cpp-client", "1.0");
    const auto result = client.sync().call_tool("structured", json::object());
    EXPECT_EQ(statuses.get(), (std::vector<mcp_status>{MCP_INVALID_ARGUMENT, MCP_OK}));
    EXPECT_EQ(result.structuredContent, json::parse(deepest));
}

TEST(CApiServerTest, ASecondToolOfTheSameNameIsRefused) {
    CServer server;
    server.add_tool("tool", [](mcp_ctx*, const std::string&) {});
    Body body = [](mcp_ctx*, const std::string&) {};
    EXPECT_EQ(mcp_server_add_tool(server.get(), "tool", nullptr, R"({"type":"object"})",
                                  c_api_test::run_body, &body),
              MCP_INVALID_ARGUMENT);
}

TEST(CApiServerTest, PromptArgumentsOfTheWrongShapeAreRefused) {
    CServer server;
    Body body = [](mcp_ctx*, const std::string&) {};
    EXPECT_EQ(mcp_server_add_text_prompt(server.get(), "greet", nullptr, R"([{"required":true}])",
                                         c_api_test::run_body, &body),
              MCP_INVALID_ARGUMENT);
    EXPECT_NE(std::string(mcp_last_error_message()).find("arguments_json"), std::string::npos)
        << mcp_last_error_message();
}

TEST(CApiServerTest, ZeroIsRefusedWhereAtLeastOneIsNeeded) {
    CServer server;
    EXPECT_EQ(mcp_server_set_callback_threads(server.get(), 0), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_server_set_max_waiting(server.get(), 0), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_server_set_question_timeout_ms(server.get(), 0), MCP_INVALID_ARGUMENT);
}

TEST(CApiServerTest, AHostThatIsNoAddressIsRefused) {
    CServer server;
    EXPECT_EQ(mcp_server_run_http(server.get(), "not an address", 0), MCP_INVALID_ARGUMENT);
}

TEST(CApiServerTest, ThePortIsZeroWhileTheServerDoesNotListen) {
    CServer server;
    std::uint16_t port = 1;
    EXPECT_EQ(mcp_server_bound_port(server.get(), &port), MCP_OK);
    EXPECT_EQ(port, 0);
}

TEST(CApiServerTest, StopWithoutARunDoesNothing) {
    CServer server;
    EXPECT_EQ(mcp_server_stop(server.get()), MCP_OK);
    server.start();
    EXPECT_NE(server.port(), 0);
    EXPECT_EQ(server.stop(), MCP_OK);
}

// A setting is refused from the moment a run begins, which is before the run listens.
TEST(CApiServerTest, StopEndsARunThatDoesNotListenYet) {
    for (int round = 0; round < 20; ++round) {
        mcp_server* server = nullptr;
        ASSERT_EQ(mcp_server_create("c-server", "1.0", &server), MCP_OK);
        Signal returned;
        mcp_status run_status = MCP_ERROR;
        std::thread run([&] {
            run_status = mcp_server_run_http(server, "127.0.0.1", 0);
            returned.set();
        });
        bool begun = false;
        const auto deadline = std::chrono::steady_clock::now() + g_hang_guard;
        while (!begun && std::chrono::steady_clock::now() < deadline) {
            begun = mcp_server_set_callback_threads(server, 1) == MCP_WRONG_STATE;
        }
        EXPECT_EQ(mcp_server_stop(server), MCP_OK);
        const bool ended = returned.wait();
        EXPECT_EQ(mcp_server_destroy(server), MCP_OK);
        run.join();
        ASSERT_TRUE(begun);
        ASSERT_TRUE(ended) << "the stop of round " << round << " did not end the run";
        EXPECT_EQ(run_status, MCP_OK);
    }
}

TEST(CApiServerTest, APortInUseIsASystemError) {
    CServer first;
    first.start();
    CServer second;
    EXPECT_EQ(mcp_server_run_http(second.get(), "127.0.0.1", first.port()), MCP_SYSTEM_ERROR);
    EXPECT_STRNE(mcp_last_error_message(), "");
}

TEST(CApiServerTest, ASecondRunIsRefusedWhileOneIsInProgress) {
    CServer server;
    server.start();
    EXPECT_EQ(mcp_server_run_http(server.get(), "127.0.0.1", 0), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_server_run_stdio(server.get()), MCP_WRONG_STATE);
}

TEST(CApiServerTest, SettingsAndRegistrationsAreRefusedAfterTheFirstRun) {
    CServer server;
    server.start();
    ASSERT_EQ(server.stop(), MCP_OK);
    Body body = [](mcp_ctx*, const std::string&) {};
    const char* const origins[] = {"https://app.example"};
    EXPECT_EQ(mcp_server_add_tool(server.get(), "late", nullptr, R"({"type":"object"})",
                                  c_api_test::run_body, &body),
              MCP_WRONG_STATE);
    EXPECT_EQ(mcp_server_add_text_resource(server.get(), "test://late", "late", nullptr,
                                           c_api_test::run_body, &body),
              MCP_WRONG_STATE);
    EXPECT_EQ(
        mcp_server_add_text_prompt(server.get(), "late", nullptr, nullptr, c_api_test::run_body, &body),
        MCP_WRONG_STATE);
    EXPECT_EQ(mcp_server_set_callback_threads(server.get(), 2), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_server_set_max_waiting(server.get(), 2), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_server_set_question_timeout_ms(server.get(), 100), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_server_on_deprecation(server.get(), nullptr, nullptr), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_server_set_bearer_validator(server.get(), nullptr, nullptr), MCP_WRONG_STATE);
    EXPECT_EQ(mcp_server_set_allowed_origins(server.get(), origins, 1), MCP_WRONG_STATE);
}

TEST(CApiServerTest, AServerRunsAgainAfterItsRunEnded) {
    CServer server;
    server.add_tool("hello", [](mcp_ctx* ctx, const std::string&) { mcp_ctx_add_text(ctx, "hi"); });
    server.start();
    ASSERT_EQ(server.stop(), MCP_OK);
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("hello", json::object()), 0), "hi");
}

TEST(CApiServerTest, DestroyStopsARunAndWaitsForIt) {
    CServer server;
    server.start();
    EXPECT_EQ(server.destroy(), MCP_OK);
    EXPECT_EQ(server.join(), MCP_OK);
}

TEST(CApiServerTest, DestroyFromACallbackIsRefused) {
    CServer server;
    Guarded<mcp_status> destroyed;
    server.add_tool("destroy", [&](mcp_ctx* ctx, const std::string&) {
        destroyed.set(mcp_server_destroy(server.get()));
        mcp_ctx_add_text(ctx, "still here");
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("destroy", json::object()), 0), "still here");
    EXPECT_EQ(destroyed.get(), MCP_WRONG_THREAD);
}

TEST(CApiServerTest, DestroyWaitsForARunningCallback) {
    CServer server;
    Signal entered;
    Signal release;
    std::atomic<bool> finished{false};
    server.add_tool("slow", [&](mcp_ctx*, const std::string&) {
        entered.set();
        release.wait(g_release_guard);
        finished = true;
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.sync().connect("cpp-client", "1.0");
    std::thread caller([&] {
        try {
            static_cast<void>(client.sync().call_tool("slow", json::object()));
        } catch (const std::exception&) {
            // The answer may be lost with the connection.
        }
    });
    ASSERT_TRUE(entered.wait());

    std::atomic<bool> destroyed{false};
    mcp_status status = MCP_ERROR;
    std::thread destroyer([&] {
        status = server.destroy();
        destroyed = true;
    });
    // Time is the subject: destroy must still be waiting while the callback runs.
    EXPECT_FALSE(eventually([&] { return destroyed.load(); }, std::chrono::milliseconds(200)));
    release.set();
    destroyer.join();
    EXPECT_TRUE(finished.load());
    EXPECT_EQ(status, MCP_OK);
    caller.join();
}

TEST(CApiServerTest, DestroyWhileRequestsAreServedLeavesNoCallbackRunning) {
    CServer server;
    std::atomic<int> entered{0};
    std::atomic<int> returned{0};
    server.add_tool("work", [&](mcp_ctx* ctx, const std::string&) {
        ++entered;
        mcp_ctx_report_progress(ctx, 1, 0, nullptr);
        mcp_ctx_add_text(ctx, "done");
        ++returned;
    });
    server.start();
    const std::string url = server.url();
    std::vector<std::thread> callers;
    for (int caller = 0; caller < 3; ++caller) {
        callers.emplace_back([&] {
            try {
                mcp::Client client(mcp::Endpoint::http(url), client_options(false));
                client.sync().connect("cpp-client", "1.0");
                for (;;) {
                    static_cast<void>(client.sync().call_tool("work", json::object()));
                }
            } catch (const std::exception&) {
                // The server is gone.
            }
        });
    }
    EXPECT_TRUE(eventually([&] { return returned.load() >= 20; }));
    EXPECT_EQ(server.destroy(), MCP_OK);
    EXPECT_EQ(entered.load(), returned.load());
    for (auto& thread : callers) {
        thread.join();
    }
}

TEST(CApiServerTest, CallbackFunctionsRefuseBadArguments) {
    CServer server;
    Guarded<std::vector<mcp_status>> statuses;
    server.add_tool("probe", [&](mcp_ctx* ctx, const std::string&) {
        statuses.set({
            mcp_ctx_add_text(ctx, nullptr),
            mcp_ctx_set_structured(ctx, "not json"),
            mcp_ctx_set_structured(ctx, "[1]"),
            mcp_ctx_set_error(ctx, nullptr),
            mcp_ctx_log(ctx, static_cast<mcp_log_level>(42), nullptr, "text"),
            mcp_ctx_log(ctx, MCP_LOG_INFO, nullptr, nullptr),
        });
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.sync().connect("cpp-client", "1.0");
    const auto result = client.sync().call_tool("probe", json::object());
    EXPECT_TRUE(result.content.empty());
    EXPECT_EQ(statuses.get(), std::vector<mcp_status>(6, MCP_INVALID_ARGUMENT));
}

TEST(CApiServerTest, CallbackStringsThatAreNotUtf8AreRefused) {
    CServer server;
    Guarded<std::vector<mcp_status>> statuses;
    server.add_tool("probe", [&](mcp_ctx* ctx, const std::string&) {
        mcp_elicit_action action = MCP_ELICIT_CANCEL;
        char* content = nullptr;
        statuses.set({
            mcp_ctx_add_text(ctx, g_not_utf8),
            mcp_ctx_set_error(ctx, g_not_utf8),
            mcp_ctx_report_progress(ctx, 1, 2, g_not_utf8),
            mcp_ctx_log(ctx, MCP_LOG_INFO, g_not_utf8, "text"),
            mcp_ctx_log(ctx, MCP_LOG_INFO, nullptr, g_not_utf8),
            mcp_ctx_elicit_form(ctx, g_not_utf8, c_api_test::g_name_form, &action, &content),
        });
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.on_elicitation(answer_with(accepted({{"name", "Ada"}})));
    client.sync().connect("cpp-client", "1.0");
    const auto result = client.sync().call_tool("probe", json::object());
    EXPECT_TRUE(result.content.empty());
    EXPECT_FALSE(result.isError.value_or(false));
    EXPECT_EQ(statuses.get(), std::vector<mcp_status>(6, MCP_INVALID_ARGUMENT));
}

TEST(CApiServerTest, ProgressThatIsNotFiniteIsRefused) {
    CServer server;
    Guarded<std::vector<mcp_status>> statuses;
    server.add_tool("probe", [&](mcp_ctx* ctx, const std::string&) {
        const double infinity = std::numeric_limits<double>::infinity();
        const double not_a_number = std::numeric_limits<double>::quiet_NaN();
        statuses.set({
            mcp_ctx_report_progress(ctx, not_a_number, 0, nullptr),
            mcp_ctx_report_progress(ctx, infinity, 0, nullptr),
            mcp_ctx_report_progress(ctx, 1, not_a_number, nullptr),
            mcp_ctx_report_progress(ctx, 1, infinity, nullptr),
            mcp_ctx_report_progress(ctx, 1, -infinity, nullptr),
        });
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.sync().connect("cpp-client", "1.0");
    std::atomic<int> reports{0};
    mcp::RequestOptions options;
    options.on_progress = [&](const mcp::ProgressNotificationParams&) { ++reports; };
    static_cast<void>(client.sync().call_tool("probe", json::object(), options));
    EXPECT_EQ(statuses.get(), std::vector<mcp_status>(5, MCP_INVALID_ARGUMENT));
    EXPECT_EQ(reports.load(), 0);
}

TEST(CApiServerTest, ACallbackThatThrowsFailsItsRequest) {
    CServer server;
    server.add_tool("throws", [](mcp_ctx*, const std::string&) { throw std::runtime_error("boom"); });
    server.add_tool("hello", [](mcp_ctx* ctx, const std::string&) { mcp_ctx_add_text(ctx, "hi"); });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.sync().connect("cpp-client", "1.0");
    const auto failed = client.sync().call_tool("throws", json::object());
    EXPECT_TRUE(failed.isError.value_or(false));
    EXPECT_EQ(text_at(client.sync().call_tool("hello", json::object()), 0), "hi");
}

TEST(CApiServerTest, DeprecationNoticesGoToTheCallback) {
    CServer server;
    Guarded<std::vector<std::string>> notices;
    ASSERT_EQ(
        mcp_server_on_deprecation(
            server.get(),
            [](const char* feature, const char* proposal, const char* migration, void* user_data) {
                static_cast<Guarded<std::vector<std::string>>*>(user_data)->update(
                    [&](std::vector<std::string>& seen) {
                        seen.push_back(std::string(feature) + "|" + proposal + "|" +
                                       (*migration != '\0' ? "migration" : ""));
                    });
            },
            &notices),
        MCP_OK);
    server.add_tool("log", [](mcp_ctx* ctx, const std::string&) {
        EXPECT_EQ(mcp_ctx_log(ctx, MCP_LOG_INFO, nullptr, "first"), MCP_OK);
        EXPECT_EQ(mcp_ctx_log(ctx, MCP_LOG_INFO, nullptr, "second"), MCP_OK);
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.sync().connect("cpp-client", "1.0");
    static_cast<void>(client.sync().call_tool("log", json::object()));
    EXPECT_EQ(notices.get(), std::vector<std::string>{"Logging|SEP-2577|migration"});
}

TEST(CApiServerTest, TheBearerValidatorDecidesOnEachToken) {
    CServer server;
    Guarded<std::vector<std::string>> tokens;
    ASSERT_EQ(mcp_server_set_bearer_validator(
                  server.get(),
                  [](const char* token, void* user_data) -> int {
                      static_cast<Guarded<std::vector<std::string>>*>(user_data)->update(
                          [&](std::vector<std::string>& seen) { seen.emplace_back(token); });
                      return std::string(token) == "right" ? 1 : 0;
                  },
                  &tokens),
              MCP_OK);
    server.start();

    const auto refused = client_with(server, "wrong", "");
    EXPECT_EQ(refused_status(*refused), 401U);
    const auto allowed = client_with(server, "right", "");
    EXPECT_EQ(refused_status(*allowed), std::nullopt);
    const auto seen = tokens.get();
    ASSERT_FALSE(seen.empty());
    EXPECT_EQ(seen.front(), "wrong");
    EXPECT_EQ(seen.back(), "right");
}

TEST(CApiServerTest, ABearerTokenThatIsNotUtf8IsRefusedWithoutTheValidator) {
    CServer server;
    Guarded<std::vector<std::string>> tokens;
    ASSERT_EQ(mcp_server_set_bearer_validator(
                  server.get(),
                  [](const char* token, void* user_data) -> int {
                      static_cast<Guarded<std::vector<std::string>>*>(user_data)->update(
                          [&](std::vector<std::string>& seen) { seen.emplace_back(token); });
                      return 1;
                  },
                  &tokens),
              MCP_OK);
    server.start();

    const auto client = client_with(server, g_not_utf8, "");
    EXPECT_EQ(refused_status(*client), 401U);
    EXPECT_EQ(tokens.get(), std::vector<std::string>{});
}

TEST(CApiServerTest, ARequestFromAnOriginNotListedIsRefused) {
    CServer server;
    const char* const origins[] = {"https://app.example"};
    ASSERT_EQ(mcp_server_set_allowed_origins(server.get(), origins, 1), MCP_OK);
    server.start();

    const auto listed = client_with(server, "", "https://app.example");
    EXPECT_EQ(refused_status(*listed), std::nullopt);
    const auto other = client_with(server, "", "https://other.example");
    EXPECT_EQ(refused_status(*other), 403U);
    const auto none = client_with(server, "", "");
    EXPECT_EQ(refused_status(*none), std::nullopt);
}

TEST(CApiServerTest, NotifyFromTheEventLoopIsRefused) {
    struct Probe {
        mcp_server* server = nullptr;
        Guarded<mcp_status> status;
    };
    CServer server;
    Probe probe;
    probe.server = server.get();
    ASSERT_EQ(mcp_server_set_bearer_validator(
                  server.get(),
                  [](const char*, void* user_data) -> int {
                      auto* seen = static_cast<Probe*>(user_data);
                      seen->status.set(mcp_server_notify_resource_updated(seen->server, "test://x"));
                      return 1;
                  },
                  &probe),
              MCP_OK);
    server.start();
    const auto client = client_with(server, "token", "");
    EXPECT_EQ(refused_status(*client), std::nullopt);
    EXPECT_EQ(probe.status.get(), MCP_WRONG_THREAD);
}

TEST(CApiServerTest, AResourceUpdateReachesItsSubscriber) {
    CServer server;
    Body read = [](mcp_ctx* ctx, const std::string&) { mcp_ctx_add_text(ctx, "notes"); };
    ASSERT_EQ(mcp_server_add_text_resource(server.get(), "test://notes", "notes", nullptr,
                                           c_api_test::run_body, &read),
              MCP_OK);
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    Guarded<std::string> updated;
    client.on_notification("notifications/resources/updated",
                           [&](const json& params) { updated.set(params.value("uri", "")); });
    client.sync().connect("cpp-client", "1.0");
    client.sync().subscribe_resource("test://notes");

    EXPECT_EQ(mcp_server_notify_resource_updated(server.get(), "test://notes"), MCP_OK);
    EXPECT_TRUE(eventually([&] { return updated.get() == "test://notes"; }));
}

TEST(CApiServerTest, EveryLevelPassesUntilALegacyClientSetsOne) {
    CServer server;
    server.add_tool("log", [](mcp_ctx* ctx, const std::string&) {
        EXPECT_EQ(mcp_ctx_log(ctx, MCP_LOG_DEBUG, nullptr, "detail"), MCP_OK);
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    Guarded<std::vector<std::string>> logs;
    client.on_notification("notifications/message", [&](const json& params) {
        logs.update([&](std::vector<std::string>& seen) { seen.push_back(params.value("data", "")); });
    });
    client.sync().connect("cpp-client", "1.0");
    static_cast<void>(client.sync().call_tool("log", json::object()));
    EXPECT_EQ(logs.get(), std::vector<std::string>{"detail"});
}

TEST(CApiServerTest, AModernRequestWithoutALogLevelGetsNoLogs) {
    CServer server;
    Guarded<mcp_status> logged;
    server.add_tool("log", [&](mcp_ctx* ctx, const std::string&) {
        logged.set(mcp_ctx_log(ctx, MCP_LOG_EMERGENCY, nullptr, "fire"));
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(true));
    Guarded<int> logs;
    client.on_notification("notifications/message",
                           [&](const json&) { logs.update([](int& count) { ++count; }); });
    client.sync().connect("cpp-client", "1.0");
    static_cast<void>(client.sync().call_tool("log", json::object()));
    EXPECT_EQ(logged.get(), MCP_OK);
    EXPECT_EQ(logs.get(), 0);
}

TEST(CApiServerTest, AClientErrorIsNoAnswerInALegacySession) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    client.on_elicitation([](const mcp::ElicitRequestParams&) -> mcp::Task<mcp::ElicitResult> {
        throw std::runtime_error("the user is away");
    });
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("ask", json::object()), 0), "went on");
    const Asked got = asked.get();
    EXPECT_EQ(got.status, MCP_NO_ANSWER);
    EXPECT_NE(got.message.find("the user is away"), std::string::npos) << got.message;
    EXPECT_EQ(got.content, "(null)");
}

TEST(CApiServerTest, AQuestionTimesOutWithNoAnswerInALegacySession) {
    CServer server;
    ASSERT_EQ(mcp_server_set_question_timeout_ms(server.get(), 50), MCP_OK);
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    Signal arrived;
    const auto release = std::make_shared<std::atomic<bool>>(false);
    client.on_elicitation(answer_when(arrived, release, accepted({{"name", "late"}})));
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("ask", json::object()), 0), "went on");
    EXPECT_TRUE(arrived.is_set());
    EXPECT_EQ(asked.get().status, MCP_NO_ANSWER);
    release->store(true);
}

TEST(CApiServerTest, AQuestionTimesOutAbandonedInAModernSession) {
    CServer server;
    ASSERT_EQ(mcp_server_set_question_timeout_ms(server.get(), 50), MCP_OK);
    Guarded<Asked> asked;
    const auto release = std::make_shared<std::atomic<bool>>(false);
    server.add_tool("ask", [&](mcp_ctx* ctx, const std::string&) {
        asked.set(c_api_test::ask(ctx));
        release->store(true);
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(true));
    Signal arrived;
    client.on_elicitation(answer_when(arrived, release, accepted({{"name", "late"}})));
    client.sync().connect("cpp-client", "1.0");
    // The request is over by the time the answer comes.
    EXPECT_THROW(static_cast<void>(client.sync().call_tool("ask", json::object())), mcp::McpError);
    EXPECT_EQ(asked.get().status, MCP_ABANDONED);
}

// A 2026-07-28 client that cancels sends nothing while it holds the question, so the server
// learns of it only when the question expires.
TEST(CApiServerTest, ACancelledLegacyRequestAbandonsItsQuestion) {
    CServer server;
    Guarded<Asked> asked;
    std::atomic<int> cancelled{-1};
    Signal returned;
    server.add_tool("ask", [&](mcp_ctx* ctx, const std::string&) {
        asked.set(c_api_test::ask(ctx));
        cancelled = mcp_ctx_is_cancelled(ctx);
        returned.set();
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(false));
    Signal arrived;
    const auto release = std::make_shared<std::atomic<bool>>(false);
    client.on_elicitation(answer_when(arrived, release, accepted({{"name", "Ada"}})));
    client.sync().connect("cpp-client", "1.0");

    const mcp::CancellationToken token;
    std::thread caller([&] {
        mcp::RequestOptions options;
        options.cancellation = token;
        try {
            static_cast<void>(client.sync().call_tool("ask", json::object(), options));
        } catch (const std::exception&) {
            // Cancelled.
        }
    });
    ASSERT_TRUE(arrived.wait());
    token.cancel();
    EXPECT_TRUE(returned.wait());
    EXPECT_EQ(asked.get().status, MCP_ABANDONED);
    EXPECT_EQ(cancelled.load(), 1);
    release->store(true);
    caller.join();
}

TEST(CApiServerTest, DestroyAbandonsAQuestionThatOutlastsTheHttpDrain) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(true));
    Signal arrived;
    const auto release = std::make_shared<std::atomic<bool>>(false);
    client.on_elicitation(answer_when(arrived, release, accepted({{"name", "late"}})));
    client.sync().connect("cpp-client", "1.0");
    std::thread caller([&] {
        try {
            static_cast<void>(client.sync().call_tool("ask", json::object()));
        } catch (const std::exception&) {
            // The server is gone by the time the answer comes.
        }
    });
    ASSERT_TRUE(arrived.wait());
    // Returns once the run gave up on the question, at HttpRunOptions::shutdown_timeout.
    EXPECT_EQ(server.destroy(), MCP_OK);
    EXPECT_EQ(asked.get().status, MCP_ABANDONED);
    release->store(true);
    caller.join();
}

TEST_P(CApiServerEraTest, AToolReturnsItsTextAndStructuredContent) {
    CServer server;
    server.add_tool("describe", [](mcp_ctx* ctx, const std::string& arguments) {
        EXPECT_EQ(mcp_ctx_add_text(ctx, arguments.c_str()), MCP_OK);
        EXPECT_EQ(mcp_ctx_add_text(ctx, "second"), MCP_OK);
        EXPECT_EQ(mcp_ctx_set_structured(ctx, R"({"sum":3})"), MCP_OK);
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");
    const auto result = client.sync().call_tool("describe", json{{"a", 1}});
    ASSERT_EQ(result.content.size(), 2U);
    EXPECT_EQ(json::parse(text_at(result, 0)), json({{"a", 1}}));
    EXPECT_EQ(text_at(result, 1), "second");
    EXPECT_EQ(result.structuredContent, json({{"sum", 3}}));
    EXPECT_FALSE(result.isError.value_or(false));
}

TEST_P(CApiServerEraTest, StructuredContentWithoutTextAddsItsTextForm) {
    CServer server;
    server.add_tool("sum", [](mcp_ctx* ctx, const std::string&) {
        EXPECT_EQ(mcp_ctx_set_structured(ctx, R"({"sum":3})"), MCP_OK);
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");
    const auto result = client.sync().call_tool("sum", json::object());
    ASSERT_EQ(result.content.size(), 1U);
    EXPECT_EQ(json::parse(text_at(result, 0)), json({{"sum", 3}}));
    EXPECT_EQ(result.structuredContent, json({{"sum", 3}}));
}

TEST_P(CApiServerEraTest, AToolErrorIsAnErrorResultWithTheMessage) {
    CServer server;
    server.add_tool("fail", [](mcp_ctx* ctx, const std::string&) {
        mcp_ctx_add_text(ctx, "dropped");
        EXPECT_EQ(mcp_ctx_set_error(ctx, "it broke"), MCP_OK);
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");
    const auto result = client.sync().call_tool("fail", json::object());
    EXPECT_TRUE(result.isError.value_or(false));
    ASSERT_EQ(result.content.size(), 1U);
    EXPECT_EQ(text_at(result, 0), "it broke");
}

TEST_P(CApiServerEraTest, AResourceIsReadAsTextContents) {
    CServer server;
    Guarded<mcp_status> structured;
    Body read = [&](mcp_ctx* ctx, const std::string& uri) {
        mcp_ctx_add_text(ctx, uri.c_str());
        mcp_ctx_add_text(ctx, "second");
        structured.set(mcp_ctx_set_structured(ctx, "{}"));
    };
    ASSERT_EQ(mcp_server_add_text_resource(server.get(), "test://notes", "notes", "text/markdown",
                                           c_api_test::run_body, &read),
              MCP_OK);
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");

    const auto listed = client.sync().list_resources();
    ASSERT_EQ(listed.resources.size(), 1U);
    EXPECT_EQ(listed.resources[0].name, "notes");
    const auto result = client.sync().read_resource("test://notes");
    ASSERT_EQ(result.contents.size(), 2U);
    const auto* first = std::get_if<mcp::TextResourceContents>(&result.contents[0]);
    const auto* second = std::get_if<mcp::TextResourceContents>(&result.contents[1]);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(first->uri, "test://notes");
    EXPECT_EQ(first->text, "test://notes");
    EXPECT_EQ(first->mimeType, "text/markdown");
    EXPECT_EQ(second->text, "second");
    EXPECT_EQ(structured.get(), MCP_WRONG_STATE);
}

TEST_P(CApiServerEraTest, AResourceErrorAnswersWithAJsonRpcError) {
    CServer server;
    Body read = [](mcp_ctx* ctx, const std::string&) { mcp_ctx_set_error(ctx, "no such note"); };
    ASSERT_EQ(mcp_server_add_text_resource(server.get(), "test://notes", "notes", nullptr,
                                           c_api_test::run_body, &read),
              MCP_OK);
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");
    try {
        static_cast<void>(client.sync().read_resource("test://notes"));
        FAIL() << "the read succeeded";
    } catch (const mcp::McpError& error) {
        EXPECT_EQ(error.code(), jsonrpc::g_INTERNAL_ERROR);
        EXPECT_NE(error.message().find("no such note"), std::string::npos) << error.message();
    }
}

TEST_P(CApiServerEraTest, APromptRendersItsTextsAsUserMessages) {
    CServer server;
    Body render = [](mcp_ctx* ctx, const std::string& arguments) {
        const std::string who = json::parse(arguments).value("who", "nobody");
        mcp_ctx_add_text(ctx, ("Hello " + who).c_str());
        mcp_ctx_add_text(ctx, "How are you?");
    };
    ASSERT_EQ(mcp_server_add_text_prompt(server.get(), "greet", "Greets someone",
                                         R"([{"name":"who","description":"Who","required":true}])",
                                         c_api_test::run_body, &render),
              MCP_OK);
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");

    const auto listed = client.sync().list_prompts();
    ASSERT_EQ(listed.prompts.size(), 1U);
    ASSERT_TRUE(listed.prompts[0].arguments.has_value());
    ASSERT_EQ(listed.prompts[0].arguments->size(), 1U);
    EXPECT_EQ(listed.prompts[0].arguments->front().name, "who");
    EXPECT_EQ(listed.prompts[0].arguments->front().required, true);

    const auto result = client.sync().get_prompt("greet", {{"who", "Ada"}});
    EXPECT_EQ(result.description, "Greets someone");
    ASSERT_EQ(result.messages.size(), 2U);
    EXPECT_EQ(result.messages[0].role, mcp::Role::eUser);
    const auto* first = std::get_if<mcp::TextContent>(&result.messages[0].content);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->text, "Hello Ada");
}

TEST_P(CApiServerEraTest, APromptWithoutARequiredArgumentIsRefused) {
    CServer server;
    std::atomic<bool> called{false};
    Body render = [&](mcp_ctx*, const std::string&) { called = true; };
    ASSERT_EQ(mcp_server_add_text_prompt(server.get(), "greet", nullptr,
                                         R"([{"name":"who","required":true}])", c_api_test::run_body,
                                         &render),
              MCP_OK);
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");
    try {
        static_cast<void>(client.sync().get_prompt("greet"));
        FAIL() << "the prompt was rendered";
    } catch (const mcp::McpError& error) {
        EXPECT_EQ(error.code(), jsonrpc::g_INVALID_PARAMS);
        EXPECT_NE(error.message().find("who"), std::string::npos) << error.message();
    }
    EXPECT_FALSE(called.load());
}

TEST_P(CApiServerEraTest, ProgressAndLogArriveBeforeTheResult) {
    CServer server;
    server.add_tool("work", [](mcp_ctx* ctx, const std::string&) {
        EXPECT_EQ(mcp_ctx_report_progress(ctx, 1, 2, "half"), MCP_OK);
        EXPECT_EQ(mcp_ctx_log(ctx, MCP_LOG_WARNING, "worker", "careful"), MCP_OK);
        EXPECT_EQ(mcp_ctx_is_cancelled(ctx), 0);
        mcp_ctx_add_text(ctx, "done");
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    Guarded<std::vector<std::string>> events;
    client.on_notification("notifications/message", [&](const json& params) {
        events.update([&](std::vector<std::string>& seen) {
            seen.push_back("log:" + params.value("level", "") + ":" + params.value("logger", "") + ":" +
                           params.value("data", ""));
        });
    });
    client.sync().connect("cpp-client", "1.0");
    mcp::RequestOptions options;
    options.on_progress = [&](const mcp::ProgressNotificationParams& progress) {
        events.update([&](std::vector<std::string>& seen) {
            seen.push_back("progress:" + std::to_string(progress.progress) + "/" +
                           std::to_string(progress.total.value_or(0)) + ":" +
                           progress.message.value_or(""));
        });
    };
    if (modern()) {
        options.log_level = mcp::LoggingLevel::eDebug;
    }
    const auto result = client.sync().call_tool("work", json::object(), options);
    // Read without waiting: both were delivered before the call returned.
    EXPECT_EQ(events.get(), (std::vector<std::string>{"progress:1.000000/2.000000:half",
                                                      "log:warning:worker:careful"}));
    EXPECT_EQ(text_at(result, 0), "done");
}

TEST_P(CApiServerEraTest, ALogBelowTheLevelAskedForIsNotSent) {
    CServer server;
    server.add_tool("log", [](mcp_ctx* ctx, const std::string&) {
        EXPECT_EQ(mcp_ctx_log(ctx, MCP_LOG_INFO, nullptr, "quiet"), MCP_OK);
        EXPECT_EQ(mcp_ctx_log(ctx, MCP_LOG_ERROR, nullptr, "loud"), MCP_OK);
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    Guarded<std::vector<std::string>> logs;
    client.on_notification("notifications/message", [&](const json& params) {
        logs.update([&](std::vector<std::string>& seen) { seen.push_back(params.value("data", "")); });
    });
    client.sync().connect("cpp-client", "1.0");
    mcp::RequestOptions options;
    if (modern()) {
        options.log_level = mcp::LoggingLevel::eWarning;
    } else {
        client.sync().set_log_level(mcp::LoggingLevel::eWarning);
    }
    static_cast<void>(client.sync().call_tool("log", json::object(), options));
    EXPECT_EQ(logs.get(), std::vector<std::string>{"loud"});
}

TEST_P(CApiServerEraTest, AnAcceptedFormReturnsItsContent) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    Guarded<json> question;
    client.on_elicitation([&](const mcp::ElicitRequestParams& params) -> mcp::Task<mcp::ElicitResult> {
        question.set(json(params));
        return c_api_test::answer_once(
            std::make_shared<std::atomic<bool>>(true),
            std::make_shared<const mcp::ElicitResult>(accepted({{"name", "Ada"}})));
    });
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("ask", json::object()), 0), "went on");
    const Asked got = asked.get();
    ASSERT_EQ(got.status, MCP_OK) << got.message;
    EXPECT_EQ(got.action, MCP_ELICIT_ACCEPT);
    EXPECT_EQ(json::parse(got.content), json({{"name", "Ada"}}));
    const json sent = question.get();
    EXPECT_EQ(sent.value("message", ""), "Who are you?");
    EXPECT_EQ(sent.value("requestedSchema", json()), json::parse(c_api_test::g_name_form));
}

TEST_P(CApiServerEraTest, ADeclinedFormReturnsNoContent) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    mcp::ElicitResult declined;
    declined.action = mcp::ElicitAction::eDecline;
    client.on_elicitation(answer_with(declined));
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("ask", json::object()), 0), "went on");
    const Asked got = asked.get();
    ASSERT_EQ(got.status, MCP_OK) << got.message;
    EXPECT_EQ(got.action, MCP_ELICIT_DECLINE);
    EXPECT_EQ(got.content, "(null)");
}

TEST_P(CApiServerEraTest, ACancelledFormReturnsNoContent) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    mcp::ElicitResult cancelled;
    cancelled.action = mcp::ElicitAction::eCancel;
    client.on_elicitation(answer_with(cancelled));
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("ask", json::object()), 0), "went on");
    const Asked got = asked.get();
    ASSERT_EQ(got.status, MCP_OK) << got.message;
    EXPECT_EQ(got.action, MCP_ELICIT_CANCEL);
    EXPECT_EQ(got.content, "(null)");
}

TEST_P(CApiServerEraTest, AClientWithoutFormElicitationIsUnsupported) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("ask", json::object()), 0), "went on");
    EXPECT_EQ(asked.get().status, MCP_UNSUPPORTED);
    EXPECT_EQ(asked.get().content, "(null)");
}

TEST_P(CApiServerEraTest, ContentThatDoesNotMatchTheSchemaIsAnInvalidAnswer) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::ClientOptions options = client_options(modern());
    options.validate_elicitation_content = false;
    mcp::Client client(mcp::Endpoint::http(server.url()), options);
    client.on_elicitation(answer_with(accepted({{"name", 5}})));
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("ask", json::object()), 0), "went on");
    const Asked got = asked.get();
    EXPECT_EQ(got.status, MCP_INVALID_ANSWER);
    EXPECT_NE(got.message.find("name"), std::string::npos) << got.message;
    EXPECT_EQ(got.content, "(null)");
}

TEST_P(CApiServerEraTest, AnAnswerThatIsNoElicitationResultIsAnInvalidAnswer) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.on_request("elicitation/create",
                      [](const json&) -> mcp::Task<json> { co_return json{{"action", "maybe"}}; });
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("ask", json::object()), 0), "went on");
    const Asked got = asked.get();
    EXPECT_EQ(got.status, MCP_INVALID_ANSWER) << got.message;
    EXPECT_EQ(got.content, "(null)");
}

TEST_P(CApiServerEraTest, ASchemaThatIsNoFormIsRefusedBeforeAsking) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", [&](mcp_ctx* ctx, const std::string&) {
        asked.set(
            c_api_test::ask(ctx, R"({"type":"object","properties":{"address":{"type":"object"}}})"));
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    Signal arrived;
    client.on_elicitation(
        answer_when(arrived, std::make_shared<std::atomic<bool>>(true), accepted(json::object())));
    client.sync().connect("cpp-client", "1.0");
    static_cast<void>(client.sync().call_tool("ask", json::object()));
    EXPECT_EQ(asked.get().status, MCP_INVALID_ARGUMENT);
    EXPECT_FALSE(arrived.is_set());
}

TEST_P(CApiServerEraTest, AQuestionPastTheWaitingLimitIsBusy) {
    CServer server;
    // One callback thread less than there are may wait, so that one stays free.
    ASSERT_EQ(mcp_server_set_callback_threads(server.get(), 2), MCP_OK);
    Guarded<std::map<std::string, Asked>> asked;
    server.add_tool("ask", [&](mcp_ctx* ctx, const std::string& arguments) {
        const Asked got = c_api_test::ask(ctx);
        asked.update([&](std::map<std::string, Asked>& all) {
            all[json::parse(arguments).value("who", "")] = got;
        });
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    Signal arrived;
    const auto release = std::make_shared<std::atomic<bool>>(false);
    client.on_elicitation(answer_when(arrived, release, accepted({{"name", "Ada"}})));
    client.sync().connect("cpp-client", "1.0");

    std::thread first(
        [&] { static_cast<void>(client.sync().call_tool("ask", json{{"who", "first"}})); });
    ASSERT_TRUE(arrived.wait());
    static_cast<void>(client.sync().call_tool("ask", json{{"who", "second"}}));
    EXPECT_EQ(asked.get()["second"].status, MCP_BUSY);
    release->store(true);
    first.join();
    EXPECT_EQ(asked.get()["first"].status, MCP_OK);
}

TEST_P(CApiServerEraTest, TheWaitingLimitSetIsTheOneApplied) {
    CServer server;
    ASSERT_EQ(mcp_server_set_max_waiting(server.get(), 1), MCP_OK);
    Guarded<std::map<std::string, Asked>> asked;
    server.add_tool("ask", [&](mcp_ctx* ctx, const std::string& arguments) {
        const Asked got = c_api_test::ask(ctx);
        asked.update([&](std::map<std::string, Asked>& all) {
            all[json::parse(arguments).value("who", "")] = got;
        });
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    Signal arrived;
    const auto release = std::make_shared<std::atomic<bool>>(false);
    client.on_elicitation(answer_when(arrived, release, accepted({{"name", "Ada"}})));
    client.sync().connect("cpp-client", "1.0");

    std::thread first(
        [&] { static_cast<void>(client.sync().call_tool("ask", json{{"who", "first"}})); });
    ASSERT_TRUE(arrived.wait());
    static_cast<void>(client.sync().call_tool("ask", json{{"who", "second"}}));
    EXPECT_EQ(asked.get()["second"].status, MCP_BUSY);
    release->store(true);
    first.join();
    EXPECT_EQ(asked.get()["first"].status, MCP_OK);
}

TEST_P(CApiServerEraTest, RequestsAtOnceAreEachAnswered) {
    CServer server;
    server.add_tool("echo", [](mcp_ctx* ctx, const std::string& arguments) {
        mcp_ctx_report_progress(ctx, 1, 0, nullptr);
        mcp_ctx_log(ctx, MCP_LOG_INFO, nullptr, "working");
        mcp_ctx_add_text(ctx, arguments.c_str());
    });
    server.start();
    const std::string url = server.url();
    std::atomic<int> answered{0};
    std::vector<std::thread> callers;
    for (int caller = 0; caller < 4; ++caller) {
        callers.emplace_back([&, caller] {
            try {
                mcp::Client client(mcp::Endpoint::http(url), client_options(modern()));
                client.sync().connect("cpp-client", "1.0");
                for (int round = 0; round < 10; ++round) {
                    const json arguments{{"caller", caller}, {"round", round}};
                    const auto result = client.sync().call_tool("echo", arguments);
                    if (json::parse(text_at(result, 0)) == arguments) {
                        ++answered;
                    }
                }
            } catch (const std::exception& error) {
                ADD_FAILURE() << error.what();
            }
        });
    }
    for (auto& thread : callers) {
        thread.join();
    }
    EXPECT_EQ(answered.load(), 40);
}

TEST_P(CApiServerEraTest, StopLetsAQuestionInProgressFinish) {
    CServer server;
    Guarded<Asked> asked;
    server.add_tool("ask", asking(asked));
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    Signal arrived;
    const auto release = std::make_shared<std::atomic<bool>>(false);
    client.on_elicitation(answer_when(arrived, release, accepted({{"name", "Ada"}})));
    client.sync().connect("cpp-client", "1.0");

    Guarded<std::string> answer;
    std::thread caller([&] {
        try {
            answer.set(text_at(client.sync().call_tool("ask", json::object()), 0));
        } catch (const std::exception& error) {
            answer.set(error.what());
        }
    });
    ASSERT_TRUE(arrived.wait());
    EXPECT_EQ(mcp_server_stop(server.get()), MCP_OK);
    release->store(true);
    caller.join();
    EXPECT_EQ(server.join(), MCP_OK);
    EXPECT_EQ(asked.get().status, MCP_OK) << asked.get().message;
    EXPECT_EQ(answer.get(), "went on");
}

TEST_P(CApiServerEraTest, StopFromACallbackEndsTheRunAfterItsAnswer) {
    CServer server;
    Guarded<mcp_status> stopped;
    server.add_tool("stop", [&](mcp_ctx* ctx, const std::string&) {
        stopped.set(mcp_server_stop(server.get()));
        mcp_ctx_add_text(ctx, "stopping");
    });
    server.start();
    mcp::Client client(mcp::Endpoint::http(server.url()), client_options(modern()));
    client.sync().connect("cpp-client", "1.0");
    EXPECT_EQ(text_at(client.sync().call_tool("stop", json::object()), 0), "stopping");
    EXPECT_EQ(server.join(), MCP_OK);
    EXPECT_EQ(stopped.get(), MCP_OK);
}

INSTANTIATE_TEST_SUITE_P(Eras, CApiServerEraTest, ::testing::Bool(), c_api_test::era_name);

#if !defined(_WIN32)

namespace {

/// A program on real standard streams, in a child process: what the test writes is its standard
/// input, and the test reads its standard output.
class StdioChild {
   public:
    /// @param body Runs in the child and returns its exit status.
    explicit StdioChild(const std::function<int()>& body) {
        int to_child[2];
        int from_child[2];
        EXPECT_EQ(::pipe(to_child), 0);
        EXPECT_EQ(::pipe(from_child), 0);
        // The child ends with std::exit(), which writes what the parent's streams held at the
        // fork into its standard output.
        std::fflush(nullptr);
        child_ = ::fork();
        if (child_ == 0) {
            ::dup2(to_child[0], STDIN_FILENO);
            ::dup2(from_child[1], STDOUT_FILENO);
            for (const int descriptor : {to_child[0], to_child[1], from_child[0], from_child[1]}) {
                ::close(descriptor);
            }
            std::exit(body());
        }
        ::close(to_child[0]);
        ::close(from_child[1]);
        to_child_ = to_child[1];
        from_child_ = from_child[0];
    }

    ~StdioChild() {
        close_input();
        close_output();
        if (child_ > 0 && !reaped_) {
            ::kill(child_, SIGKILL);
            ::waitpid(child_, nullptr, 0);
        }
    }

    StdioChild(const StdioChild&) = delete;
    StdioChild& operator=(const StdioChild&) = delete;
    StdioChild(StdioChild&&) = delete;
    StdioChild& operator=(StdioChild&&) = delete;

    void send(const json& message) const {
        const std::string line = message.dump() + "\n";
        ASSERT_EQ(::write(to_child_, line.data(), line.size()), static_cast<ssize_t>(line.size()));
    }

    /// The next message the child wrote for which @p wanted holds, or null when its output ended
    /// or the hang guard passed first.
    json read_until(const std::function<bool(const json&)>& wanted) {
        const auto deadline = std::chrono::steady_clock::now() + g_hang_guard;
        for (;;) {
            const auto end = buffer_.find('\n');
            if (end != std::string::npos) {
                json message = json::parse(buffer_.substr(0, end));
                buffer_.erase(0, end + 1);
                if (wanted(message)) {
                    return message;
                }
                continue;
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            pollfd waiting{.fd = from_child_, .events = POLLIN, .revents = 0};
            if (left.count() <= 0 || ::poll(&waiting, 1, static_cast<int>(left.count())) <= 0) {
                return nullptr;
            }
            char chunk[4096];
            const auto count = ::read(from_child_, chunk, sizeof(chunk));
            if (count <= 0) {
                return nullptr;
            }
            buffer_.append(chunk, static_cast<std::size_t>(count));
        }
    }

    /// The answer to the request @p id.
    json answer_to(const json& id) {
        return read_until([&](const json& message) {
            return !message.contains("method") && message.value("id", json()) == id;
        });
    }

    void close_input() {
        if (to_child_ >= 0) {
            ::close(to_child_);
            to_child_ = -1;
        }
    }

    /// Stops reading what the child writes, so that its next write fails.
    void close_output() {
        if (from_child_ >= 0) {
            ::close(from_child_);
            from_child_ = -1;
        }
    }

    /// The status the child exited with, or -1 when it did not exit within the hang guard or
    /// was ended by a signal.
    int exit_status() {
        int status = 0;
        if (!eventually([&] { return ::waitpid(child_, &status, WNOHANG) == child_; })) {
            return -1;
        }
        reaped_ = true;
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

   private:
    pid_t child_ = -1;
    int to_child_ = -1;
    int from_child_ = -1;
    std::string buffer_;
    bool reaped_ = false;
};

/// Starts a session that begins with initialize, whose client declares @p capabilities.
void initialize(StdioChild& child, json capabilities = json::object()) {
    child.send(make_initialize_request("init", std::move(capabilities)));
    ASSERT_TRUE(child.answer_to("init").contains("result"));
    child.send({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
}

json tool_call(const json& id, const std::string& name) {
    return {{"jsonrpc", "2.0"},
            {"id", id},
            {"method", "tools/call"},
            {"params", {{"name", name}, {"arguments", json::object()}}}};
}

/// The exit status of a child whose run and destroy succeeded and whose question returned
/// @p asked.
constexpr int exit_status_of(mcp_status asked) { return 40 + static_cast<int>(asked); }

mcp_status add(mcp_server* server, const char* name, Body& body) {
    return mcp_server_add_tool(server, name, nullptr, R"({"type":"object"})", c_api_test::run_body,
                               &body);
}

}  // namespace

TEST(CApiServerStdioTest, ServesStandardStreamsUntilTheInputEnds) {
    StdioChild child([] {
        mcp_server* server = nullptr;
        Body echo = [](mcp_ctx* ctx, const std::string& arguments) {
            mcp_ctx_add_text(ctx, arguments.c_str());
        };
        if (mcp_server_create("c-stdio", "1.0", &server) != MCP_OK ||
            add(server, "echo", echo) != MCP_OK) {
            return 1;
        }
        const mcp_status run = mcp_server_run_stdio(server);
        const mcp_status destroyed = mcp_server_destroy(server);
        return run == MCP_OK && destroyed == MCP_OK ? 0 : 2;
    });
    initialize(child);
    json call = tool_call(2, "echo");
    call["params"]["arguments"] = {{"a", 1}};
    child.send(call);
    const json answer = child.answer_to(2);
    ASSERT_TRUE(answer.contains("result")) << answer;
    EXPECT_EQ(json::parse(answer["result"]["content"][0].value("text", "")), json({{"a", 1}}));
    child.close_input();
    EXPECT_EQ(child.exit_status(), 0);
}

TEST(CApiServerStdioTest, StopFromACallbackAbandonsAWaitingQuestionAtOnce) {
    StdioChild child([] {
        mcp_server* server = nullptr;
        std::atomic<int> asked{-1};
        Body ask = [&](mcp_ctx* ctx, const std::string&) { asked = c_api_test::ask(ctx).status; };
        Body stop = [&](mcp_ctx*, const std::string&) { mcp_server_stop(server); };
        if (mcp_server_create("c-stdio", "1.0", &server) != MCP_OK ||
            add(server, "ask", ask) != MCP_OK || add(server, "stop", stop) != MCP_OK) {
            return 1;
        }
        const mcp_status run = mcp_server_run_stdio(server);
        const mcp_status destroyed = mcp_server_destroy(server);
        return run == MCP_OK && destroyed == MCP_OK ? 40 + asked.load() : 2;
    });
    initialize(child, {{"elicitation", json::object()}});
    child.send(tool_call(2, "ask"));
    const json question = child.read_until(
        [](const json& message) { return message.value("method", "") == "elicitation/create"; });
    ASSERT_FALSE(question.is_null());
    child.send(tool_call(3, "stop"));
    EXPECT_EQ(child.exit_status(), exit_status_of(MCP_ABANDONED));
}

TEST(CApiServerStdioTest, DestroyFromAnotherThreadAbandonsAWaitingQuestion) {
    StdioChild child([] {
        mcp_server* server = nullptr;
        std::atomic<int> asked{-1};
        Signal go;
        Body ask = [&](mcp_ctx* ctx, const std::string&) { asked = c_api_test::ask(ctx).status; };
        Body tell = [&](mcp_ctx*, const std::string&) { go.set(); };
        if (mcp_server_create("c-stdio", "1.0", &server) != MCP_OK ||
            add(server, "ask", ask) != MCP_OK || add(server, "go", tell) != MCP_OK) {
            return 1;
        }
        mcp_status destroyed = MCP_ERROR;
        std::thread destroyer([&] {
            go.wait(g_release_guard);
            destroyed = mcp_server_destroy(server);
        });
        const mcp_status run = mcp_server_run_stdio(server);
        destroyer.join();
        return run == MCP_OK && destroyed == MCP_OK ? 40 + asked.load() : 2;
    });
    initialize(child, {{"elicitation", json::object()}});
    child.send(tool_call(2, "ask"));
    const json question = child.read_until(
        [](const json& message) { return message.value("method", "") == "elicitation/create"; });
    ASSERT_FALSE(question.is_null());
    child.send(tool_call(3, "go"));
    EXPECT_EQ(child.exit_status(), exit_status_of(MCP_ABANDONED));
}

// A setting is refused from the moment a run begins, which is before the run serves.
TEST(CApiServerStdioTest, StopEndsARunThatDoesNotServeYet) {
    for (int round = 0; round < 10; ++round) {
        StdioChild child([] {
            mcp_server* server = nullptr;
            if (mcp_server_create("c-stdio", "1.0", &server) != MCP_OK) {
                return 1;
            }
            std::thread stopper([&] {
                while (mcp_server_set_callback_threads(server, 1) != MCP_WRONG_STATE) {
                }
                mcp_server_stop(server);
            });
            const mcp_status run = mcp_server_run_stdio(server);
            stopper.join();
            const mcp_status destroyed = mcp_server_destroy(server);
            return run == MCP_OK && destroyed == MCP_OK ? 0 : 2;
        });
        // The input stays open, so only the stop ends the run.
        ASSERT_EQ(child.exit_status(), 0) << "the stop of round " << round << " did not end the run";
    }
}

TEST(CApiServerStdioTest, ACallAfterTheClientIsGoneIsAbandoned) {
    StdioChild child([] {
        mcp_server* server = nullptr;
        std::atomic<int> failed{-1};
        Body work = [&](mcp_ctx* ctx, const std::string&) {
            mcp_status status = MCP_OK;
            while (status == MCP_OK) {
                status = mcp_ctx_report_progress(ctx, 1, 0, nullptr);
            }
            failed = status;
        };
        if (mcp_server_create("c-stdio", "1.0", &server) != MCP_OK ||
            add(server, "work", work) != MCP_OK) {
            return 1;
        }
        const mcp_status run = mcp_server_run_stdio(server);
        const mcp_status destroyed = mcp_server_destroy(server);
        return run == MCP_OK && destroyed == MCP_OK ? 40 + failed.load() : 2;
    });
    initialize(child);
    json call = tool_call(2, "work");
    call["params"]["_meta"] = {{"progressToken", "p"}};
    child.send(call);
    const json progress = child.read_until(
        [](const json& message) { return message.value("method", "") == "notifications/progress"; });
    ASSERT_FALSE(progress.is_null());
    child.close_output();
    EXPECT_EQ(child.exit_status(), exit_status_of(MCP_ABANDONED));
}

#endif  // !defined(_WIN32)

}  // namespace c_api_server_test
