#include "mcp/c/mcp.h"
#include "mcp/core/version.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <thread>

namespace c_api_common_test {

TEST(CApiCommonTest, TheVersionIsTheSdkVersion) { EXPECT_EQ(mcp_version(), mcp::version()); }

TEST(CApiCommonTest, ANullHandleIsAnInvalidArgumentThatNamesIt) {
    EXPECT_EQ(mcp_server_stop(nullptr), MCP_INVALID_ARGUMENT);
    EXPECT_STREQ(mcp_last_error_message(), "server must not be NULL");
    EXPECT_EQ(mcp_client_ping(nullptr), MCP_INVALID_ARGUMENT);
    EXPECT_STREQ(mcp_last_error_message(), "client must not be NULL");
    EXPECT_EQ(mcp_ctx_add_text(nullptr, "text"), MCP_INVALID_ARGUMENT);
    EXPECT_STREQ(mcp_last_error_message(), "ctx must not be NULL");
    EXPECT_EQ(mcp_elicitation_decline(nullptr), MCP_INVALID_ARGUMENT);
    EXPECT_STREQ(mcp_last_error_message(), "request must not be NULL");
    EXPECT_EQ(mcp_last_error_code(), 0);
    EXPECT_EQ(mcp_last_error_data(), nullptr);
}

TEST(CApiCommonTest, ANullOutputIsAnInvalidArgument) {
    EXPECT_EQ(mcp_server_create("name", "1.0", nullptr), MCP_INVALID_ARGUMENT);
    const char* const argv[] = {"program", nullptr};
    EXPECT_EQ(mcp_client_create_stdio(argv, nullptr), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_create_http("http://127.0.0.1:1/mcp", nullptr, nullptr), MCP_INVALID_ARGUMENT);
}

TEST(CApiCommonTest, DestroyingNullSucceeds) {
    EXPECT_EQ(mcp_server_destroy(nullptr), MCP_OK);
    EXPECT_EQ(mcp_client_destroy(nullptr), MCP_OK);
}

TEST(CApiCommonTest, ANullToolResultReadsAsEmpty) {
    EXPECT_EQ(mcp_tool_result_is_error(nullptr), 0);
    EXPECT_EQ(mcp_tool_result_text_count(nullptr), 0U);
    EXPECT_EQ(mcp_tool_result_text(nullptr, 0), nullptr);
    EXPECT_EQ(mcp_tool_result_structured(nullptr), nullptr);
    EXPECT_EQ(mcp_tool_result_json(nullptr), nullptr);
    mcp_tool_result_free(nullptr);
    mcp_string_free(nullptr);
}

TEST(CApiCommonTest, ASuccessKeepsTheLastError) {
    ASSERT_EQ(mcp_server_stop(nullptr), MCP_INVALID_ARGUMENT);
    mcp_server* server = nullptr;
    ASSERT_EQ(mcp_server_create("name", "1.0", &server), MCP_OK);
    EXPECT_STREQ(mcp_last_error_message(), "server must not be NULL");
    EXPECT_EQ(mcp_server_destroy(server), MCP_OK);
}

TEST(CApiCommonTest, TheLastErrorBelongsToTheThreadThatFailed) {
    ASSERT_EQ(mcp_server_stop(nullptr), MCP_INVALID_ARGUMENT);
    std::string before;
    std::string after;
    std::thread other([&] {
        before = mcp_last_error_message();
        static_cast<void>(mcp_client_ping(nullptr));
        after = mcp_last_error_message();
    });
    other.join();
    EXPECT_EQ(before, "");
    EXPECT_EQ(after, "client must not be NULL");
    EXPECT_STREQ(mcp_last_error_message(), "server must not be NULL");
}

TEST(CApiCommonTest, ALogLevelThatIsNoEnumeratorIsRefused) {
    const char* const argv[] = {"program", nullptr};
    mcp_client* client = nullptr;
    ASSERT_EQ(mcp_client_create_stdio(argv, &client), MCP_OK);
    EXPECT_EQ(mcp_client_set_log_level(client, static_cast<mcp_log_level>(8)), MCP_INVALID_ARGUMENT);
    EXPECT_EQ(mcp_client_destroy(client), MCP_OK);
}

}  // namespace c_api_common_test
