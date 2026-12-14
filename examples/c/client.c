/* An MCP client written in C: it launches the server of server.c, calls its two tools, answers the
 * question the second one asks, and prints the answers. The server is ./example-c-server unless
 * another command is given on the command line. */

#include <mcp/c/mcp.h>

#include <stdio.h>
#include <stdlib.h>

/* Runs on a thread of the client while the user would answer, so it may block. */
static void answer(mcp_elicitation* request, const char* message, const char* requested_schema_json,
                   void* user_data) {
    (void)requested_schema_json;
    (void)user_data;
    printf("question: %s\n", message);
    if (mcp_elicitation_accept(request, "{\"name\":\"Grace\"}") != MCP_OK) {
        fprintf(stderr, "answer: %s\n", mcp_last_error_message());
    }
}

static int print_tool(mcp_client* client, const char* name, const char* arguments_json) {
    mcp_tool_result* result = NULL;
    size_t i;
    int ok;

    if (mcp_client_call_tool(client, name, arguments_json, &result) != MCP_OK) {
        fprintf(stderr, "%s: %s\n", name, mcp_last_error_message());
        return 0;
    }
    for (i = 0; i < mcp_tool_result_text_count(result); ++i) {
        printf("%s\n", mcp_tool_result_text(result, i));
    }
    ok = !mcp_tool_result_is_error(result);
    mcp_tool_result_free(result);
    return ok;
}

int main(int argc, char** argv) {
    static const char* const default_command[] = {"./example-c-server", NULL};
    const char* const* command = argc > 1 ? (const char* const*)(argv + 1) : default_command;
    mcp_client* client = NULL;
    int ok = 0;

    if (mcp_client_create_stdio(command, &client) == MCP_OK &&
        mcp_client_on_elicitation(client, answer, NULL) == MCP_OK &&
        mcp_client_connect(client, "c-greeter-client", "1.0.0") == MCP_OK) {
        ok = print_tool(client, "greet", "{\"name\":\"Ada\"}") && print_tool(client, "introduce", NULL);
    } else {
        fprintf(stderr, "c-greeter-client: %s\n", mcp_last_error_message());
    }
    mcp_client_destroy(client);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
