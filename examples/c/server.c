/* An MCP server written in C: a tool that greets someone, a tool that asks the user for their name,
 * a text resource and a prompt. It serves stdio, or HTTP on 127.0.0.1 when a port is given on the
 * command line. JSON reaches the callbacks as text; a real program reads it with a JSON library. */

#include <mcp/c/mcp.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Copies the string member `key` of a flat JSON object into `out`, keeping the character after
 * each backslash; returns 0 when there is none. Enough for this example's arguments. */
static int string_member(const char* json, const char* key, char* out, size_t size) {
    char quoted[64];
    const char* at;
    size_t length = 0;

    snprintf(quoted, sizeof quoted, "\"%s\"", key);
    at = strstr(json, quoted);
    if (at == NULL) {
        return 0;
    }
    at = strchr(at + strlen(quoted), '"');
    if (at == NULL) {
        return 0;
    }
    for (++at; *at != '\0' && *at != '"' && length + 1 < size; ++at) {
        if (*at == '\\' && at[1] != '\0') {
            ++at;
        }
        out[length++] = *at;
    }
    out[length] = '\0';
    return 1;
}

static void greet(mcp_ctx* ctx, const char* arguments_json, void* user_data) {
    char name[128];
    char text[160];

    (void)user_data;
    if (!string_member(arguments_json, "name", name, sizeof name)) {
        mcp_ctx_set_error(ctx, "Give the name to greet.");
        return;
    }
    snprintf(text, sizeof text, "Hello, %s!", name);
    mcp_ctx_add_text(ctx, text);
}

static void introduce(mcp_ctx* ctx, const char* arguments_json, void* user_data) {
    static const char* const schema =
        "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},"
        "\"required\":[\"name\"]}";
    mcp_elicit_action action = MCP_ELICIT_CANCEL;
    char* content = NULL;
    char name[128];
    char text[160];
    mcp_status status;

    (void)arguments_json;
    (void)user_data;
    status = mcp_ctx_elicit_form(ctx, "What is your name?", schema, &action, &content);
    if (status == MCP_ABANDONED) {
        return;
    }
    if (status != MCP_OK) {
        mcp_ctx_set_error(ctx, mcp_last_error_message());
        return;
    }
    if (action == MCP_ELICIT_ACCEPT && string_member(content, "name", name, sizeof name)) {
        snprintf(text, sizeof text, "Nice to meet you, %s!", name);
    } else {
        snprintf(text, sizeof text, "Maybe another time.");
    }
    mcp_string_free(content);
    mcp_ctx_add_text(ctx, text);
}

static void motd(mcp_ctx* ctx, const char* uri, void* user_data) {
    (void)uri;
    (void)user_data;
    mcp_ctx_add_text(ctx, "Be kind to each other.");
}

static void welcome(mcp_ctx* ctx, const char* arguments_json, void* user_data) {
    char name[128] = "";
    char text[192];

    (void)user_data;
    /* The server answers a request without the required "name" before this runs. */
    string_member(arguments_json, "name", name, sizeof name);
    snprintf(text, sizeof text, "Write a short welcome message for %s.", name);
    mcp_ctx_add_text(ctx, text);
}

int main(int argc, char** argv) {
    static const char* const name_schema =
        "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\","
        "\"description\":\"Who to greet\"}},\"required\":[\"name\"]}";
    mcp_server* server = NULL;
    mcp_status status = mcp_server_create("c-greeter", "1.0.0", &server);

    if (status == MCP_OK) {
        status =
            mcp_server_add_tool(server, "greet", "Greets someone by name", name_schema, greet, NULL);
    }
    if (status == MCP_OK) {
        status = mcp_server_add_tool(server, "introduce", "Asks for the user's name and greets them",
                                     "{\"type\":\"object\"}", introduce, NULL);
    }
    if (status == MCP_OK) {
        status = mcp_server_add_text_resource(server, "greeting://motd", "Message of the day", NULL,
                                              motd, NULL);
    }
    if (status == MCP_OK) {
        status = mcp_server_add_text_prompt(server, "welcome", "Asks for a welcome message",
                                            "[{\"name\":\"name\",\"required\":true}]", welcome, NULL);
    }
    if (status == MCP_OK) {
        status = argc > 1 ? mcp_server_run_http(server, "127.0.0.1", (uint16_t)atoi(argv[1]))
                          : mcp_server_run_stdio(server);
    }
    if (status != MCP_OK) {
        /* Standard output carries the protocol over stdio, so diagnostics go to standard error. */
        fprintf(stderr, "c-greeter: %s\n", mcp_last_error_message());
    }
    mcp_server_destroy(server);
    return status == MCP_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
