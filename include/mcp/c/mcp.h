/**
 * @file mcp.h
 * @brief C interface to the SDK's servers and clients, for C99 and every C++ standard.
 *
 * @details Conventions that hold for every function below:
 * - A function returns MCP_OK or an error status. After an error, mcp_last_error_message(),
 *   mcp_last_error_code() and mcp_last_error_data() describe it, on the thread that called.
 * - Strings are NUL-terminated UTF-8. The SDK copies each string it is given before the call
 *   returns, and refuses one that is not well-formed UTF-8 with MCP_INVALID_ARGUMENT. The command
 *   of mcp_client_create_stdio() is the exception.
 * - JSON is passed as text. JSON text given to the SDK nests arrays and objects at most 64 levels
 *   deep.
 * - A string the SDK gives ends at the first U+0000 of the text it carries, which a C string
 *   cannot hold. JSON text holds that character as an escape sequence instead.
 * - A string the SDK returns through a `char**` belongs to the caller, who frees it with
 *   mcp_string_free().
 * - A callback must not throw or longjmp out of the SDK. `user_data` is passed to it unchanged;
 *   guarding what it points to against concurrent callbacks is the program's job.
 * - A NULL handle gives MCP_INVALID_ARGUMENT; destroying NULL gives MCP_OK.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "mcp/core/export.hpp"

/**
 * @def MCP_C_DEPRECATED(message)
 * @brief Marks a C declaration deprecated; MCP_DISABLE_DEPRECATION_ATTRIBUTES turns it off, as it
 *        does for the C++ headers.
 */
#ifdef MCP_DISABLE_DEPRECATION_ATTRIBUTES
#define MCP_C_DEPRECATED(message)
#elif defined(__cplusplus) && __cplusplus >= 201402L
#define MCP_C_DEPRECATED(message) [[deprecated(message)]]
#elif defined(_MSC_VER)
#define MCP_C_DEPRECATED(message) __declspec(deprecated(message))
#elif defined(__GNUC__)
#define MCP_C_DEPRECATED(message) __attribute__((deprecated(message)))
#else
#define MCP_C_DEPRECATED(message)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @brief The result of every fallible function. */
typedef enum {
    MCP_OK = 0,
    /** A failure that no other status describes; the message says what happened. */
    MCP_ERROR = 1,
    /** An argument is NULL, out of range, not well-formed UTF-8, not valid JSON, JSON nested too
     *  deep or JSON not of the required shape. */
    MCP_INVALID_ARGUMENT = 2,
    /** The call does not fit the object's state, such as a registration after the first run. */
    MCP_WRONG_STATE = 3,
    /** The call cannot be made from this thread, such as a blocking client call from that
     *  client's own notification callback, or destroying an object from its own callback. */
    MCP_WRONG_THREAD = 4,
    /** The peer answered with a JSON-RPC error, or the request timed out or was cancelled.
     *  mcp_last_error_code() holds the JSON-RPC code. */
    MCP_REQUEST_ERROR = 5,
    /** The connection failed or closed. */
    MCP_TRANSPORT_ERROR = 6,
    /** The operating system refused, such as a port already in use. */
    MCP_SYSTEM_ERROR = 7,
    MCP_OUT_OF_MEMORY = 8,
    /** From a call inside a server callback: the request is over (cancelled, expired, its
     *  client gone, or the server stopping), so the callback should return without doing more
     *  work. The result it has set is not sent in a 2026-07-28 session; an older session may
     *  still send it. */
    MCP_ABANDONED = 9,
    /** From a question to the client: the client did not declare the capability the question
     *  needs. Nothing was sent; the request goes on. */
    MCP_UNSUPPORTED = 10,
    /** From a question to the client: the client answered with an error, or did not answer
     *  within mcp_server_set_question_timeout_ms(). Sessions older than protocol revision
     *  2026-07-28 only; the request goes on. */
    MCP_NO_ANSWER = 11,
    /** From a question to the client: the answer is malformed, or its accepted content does not
     *  match the requested schema; the message lists each mismatch. The request goes on.
     *  From a client function: the SDK cannot use the server's answer, such as a result not of
     *  the shape of its method's result, or the output schema tools/list gave the tool. */
    MCP_INVALID_ANSWER = 12,
    /** From a question to the client: as many callbacks as mcp_server_set_max_waiting() allows
     *  already wait for an answer. Nothing was sent; the request goes on. */
    MCP_BUSY = 13 /* NOLINT(readability-trailing-comma): C++98 allows no comma here. */
} mcp_status;

/** @brief MCP logging levels, most severe first. */
typedef enum {
    MCP_LOG_EMERGENCY = 0,
    MCP_LOG_ALERT = 1,
    MCP_LOG_CRITICAL = 2,
    MCP_LOG_ERROR = 3,
    MCP_LOG_WARNING = 4,
    MCP_LOG_NOTICE = 5,
    MCP_LOG_INFO = 6,
    MCP_LOG_DEBUG = 7 /* NOLINT(readability-trailing-comma): C++98 allows no comma here. */
} mcp_log_level;

/** @brief What the user did with an elicitation form. */
typedef enum {
    MCP_ELICIT_ACCEPT = 0,
    MCP_ELICIT_DECLINE = 1,
    MCP_ELICIT_CANCEL = 2 /* NOLINT(readability-trailing-comma): C++98 allows no comma here. */
} mcp_elicit_action;

/**
 * @brief The SDK version the library was built from, such as "0.6.0".
 * @return A static string.
 */
MCP_API const char* mcp_version(void);

/**
 * @brief The message of the last call on this thread that did not return MCP_OK.
 * @return Valid until the next failing call on this thread; "" before the first one.
 */
MCP_API const char* mcp_last_error_message(void);

/**
 * @brief The JSON-RPC error code of the last failure on this thread.
 *
 * @details -31000 is the SDK's own code for a connection that failed or closed. A server can
 * answer a request of a connected client with that code too. From a server process that is
 * MCP_REQUEST_ERROR, as its other errors are. From an HTTP server it is MCP_TRANSPORT_ERROR,
 * because the SDK cannot tell it there from a response stream that broke off.
 *
 * @return The code for MCP_REQUEST_ERROR, such as -32602 or -32001 for a timeout, and -31000 for
 *         the MCP_TRANSPORT_ERROR of a client's request; 0 otherwise.
 */
MCP_API int32_t mcp_last_error_code(void);

/**
 * @brief The JSON-RPC error data of the last failure on this thread, as JSON text.
 * @return NULL when the error carried no data. Valid until the next failing call on this thread.
 */
MCP_API const char* mcp_last_error_data(void);

/** @brief Frees a string the SDK returned. NULL is ignored. */
MCP_API void mcp_string_free(char* text);

/**
 * @brief Receives each deprecation notice of a server or client, instead of standard error.
 *
 * @details Called at most once per feature and object, on an SDK thread, so it must return
 * quickly and must not call the object that reports. The strings are valid during the call.
 *
 * @param feature   Its name, such as "Logging".
 * @param proposal  The proposal that deprecates it, such as "SEP-2577".
 * @param migration What the specification names instead.
 */
typedef void (*mcp_deprecation_fn)(const char* feature, const char* proposal, const char* migration,
                                   void* user_data);

/* ---------------------------------------------------------------------------------------- */

/** @brief An MCP server. */
typedef struct mcp_server mcp_server;

/** @brief The request a server callback serves; valid only during that callback, on its thread. */
typedef struct mcp_ctx mcp_ctx;

/**
 * @brief Serves tools/call for one tool.
 *
 * @details Sets the result with mcp_ctx_add_text(), mcp_ctx_set_structured() or
 * mcp_ctx_set_error(); a callback that sets nothing returns an empty result.
 *
 * @param arguments_json The call's arguments, a JSON object.
 */
typedef void (*mcp_tool_fn)(mcp_ctx* ctx, const char* arguments_json, void* user_data);

/**
 * @brief Serves resources/read for one resource.
 *
 * @details Each mcp_ctx_add_text() adds one text content; mcp_ctx_set_error() fails the request.
 */
typedef void (*mcp_resource_fn)(mcp_ctx* ctx, const char* uri, void* user_data);

/**
 * @brief Serves prompts/get for one prompt.
 *
 * @details Each mcp_ctx_add_text() adds one user message; mcp_ctx_set_error() fails the request.
 *
 * @param arguments_json The prompt's arguments, a JSON object of strings.
 */
typedef void (*mcp_prompt_fn)(mcp_ctx* ctx, const char* arguments_json, void* user_data);

/**
 * @brief Decides on the bearer token of an HTTP request.
 *
 * @details Runs on the thread that serves the connection, so it must return quickly. A token that
 * is not well-formed UTF-8 is answered with 401 without a call.
 *
 * @return Nonzero accepts the token; zero answers 401.
 */
typedef int (*mcp_bearer_validator_fn)(const char* token, void* user_data);

/**
 * @brief Creates a server.
 *
 * @param name    The server's name in its implementation info.
 * @param version The server's version in its implementation info.
 * @param server  Receives the new server, to destroy with mcp_server_destroy().
 */
MCP_API mcp_status mcp_server_create(const char* name, const char* version, mcp_server** server);

/**
 * @brief Stops the server, waits for its runs and callbacks to return, and frees it.
 *
 * @details Returns MCP_WRONG_THREAD from one of the server's own callbacks.
 */
MCP_API mcp_status mcp_server_destroy(mcp_server* server);

/**
 * @brief Sets how many threads run the server's tool, resource and prompt callbacks; 4 unless set.
 *
 * @details Those callbacks run on these threads, never on the event loop, so they may block.
 * @p threads is at least 1. Call it before the first run.
 */
MCP_API mcp_status mcp_server_set_callback_threads(mcp_server* server, unsigned threads);

/**
 * @brief Limits how many callbacks may wait for an answer from a client at once.
 *
 * @details A question past the limit returns MCP_BUSY at once, so waiting callbacks hold at most
 * that many callback threads: a limit below mcp_server_set_callback_threads() leaves the others to
 * callbacks that do not wait. Unless set, the limit is the callback threads minus one, and at least
 * 1, so with one callback thread a waiting callback holds it. @p callbacks is at least 1. Call it
 * before the first run.
 */
MCP_API mcp_status mcp_server_set_max_waiting(mcp_server* server, unsigned callbacks);

/**
 * @brief Sets how long a question to the client waits for its answer.
 *
 * @details It bounds the person's time to answer as well. Past it the question returns
 * MCP_NO_ANSWER in a session older than 2026-07-28, and MCP_ABANDONED in a 2026-07-28 session,
 * whose request then ends. Unless set, the SDK's defaults apply: Server::set_reverse_request_timeout()
 * and MrtrOptions::ttl in the C++ API. @p timeout_ms is at least 1. Call it before the first run.
 */
MCP_API mcp_status mcp_server_set_question_timeout_ms(mcp_server* server, uint32_t timeout_ms);

/**
 * @brief Routes the server's deprecation notices to @p fn; NULL silences them.
 *
 * @details Call it before the first run.
 */
MCP_API mcp_status mcp_server_on_deprecation(mcp_server* server, mcp_deprecation_fn fn,
                                             void* user_data);

/**
 * @brief Registers a tool. Call it before the first run.
 *
 * @details @p description may be NULL. @p input_schema_json is the JSON Schema of the arguments;
 * its "type" must be "object".
 */
MCP_API mcp_status mcp_server_add_tool(mcp_server* server, const char* name, const char* description,
                                       const char* input_schema_json, mcp_tool_fn fn, void* user_data);

/**
 * @brief Registers a resource read as text. Call it before the first run.
 *
 * @details A NULL @p mime_type means "text/plain".
 */
MCP_API mcp_status mcp_server_add_text_resource(mcp_server* server, const char* uri, const char* name,
                                                const char* mime_type, mcp_resource_fn fn,
                                                void* user_data);

/**
 * @brief Registers a prompt rendered as text. Call it before the first run.
 *
 * @details A request without an argument that @p arguments_json requires is answered with the
 * JSON-RPC error -32602, and @p fn is not called. @p description may be NULL. @p arguments_json
 * is NULL, or a JSON array of objects with "name" and the optional "description" and "required",
 * as prompts/list shows them.
 */
MCP_API mcp_status mcp_server_add_text_prompt(mcp_server* server, const char* name,
                                              const char* description, const char* arguments_json,
                                              mcp_prompt_fn fn, void* user_data);

/**
 * @brief Requires an `Authorization: Bearer` header on HTTP requests, checked by @p fn.
 *
 * @details NULL removes the requirement. Call it before the first run.
 */
MCP_API mcp_status mcp_server_set_bearer_validator(mcp_server* server, mcp_bearer_validator_fn fn,
                                                   void* user_data);

/**
 * @brief Allows HTTP requests whose Origin header is one of @p origins.
 *
 * @details A request without an Origin header is always allowed; one with an Origin not listed
 * is refused. @p origins is an array of @p count exact Origin values, such as
 * "https://app.example". Call it before the first run.
 */
MCP_API mcp_status mcp_server_set_allowed_origins(mcp_server* server, const char* const* origins,
                                                  size_t count);

/**
 * @brief Serves one client over standard input and output until it closes, stop is called, or
 *        SIGINT or SIGTERM arrives.
 *
 * @details Blocks the calling thread. The program's SIGINT and SIGTERM handlers are back in place
 * once the last run in progress in the process has returned. Returns MCP_WRONG_STATE while another
 * run of this server is in progress.
 */
MCP_API mcp_status mcp_server_run_stdio(mcp_server* server);

/**
 * @brief Serves Streamable HTTP on @p host and @p port until stop is called, or SIGINT or
 *        SIGTERM arrives.
 *
 * @details Blocks the calling thread. The program's SIGINT and SIGTERM handlers are back in place
 * once the last run in progress in the process has returned. Returns MCP_WRONG_STATE while another
 * run of this server is in progress. @p host is an IP address, such as "127.0.0.1", not a host
 * name. A @p port of 0 lets the system choose; mcp_server_bound_port() tells which.
 */
MCP_API mcp_status mcp_server_run_http(mcp_server* server, const char* host, uint16_t port);

/**
 * @brief Asks the running server to stop, from any thread, the server's callbacks included.
 *
 * @details Returns at once. It ends the run that mcp_server_run_stdio() or mcp_server_run_http()
 * has begun, also one that does not serve yet. Over stdio, questions that wait for the client
 * return MCP_ABANDONED at once. Over HTTP the run first lets the requests in progress finish,
 * questions included, within HttpRunOptions::shutdown_timeout in the C++ API; the questions still
 * waiting then return MCP_ABANDONED. A stop with no run in progress does nothing.
 */
MCP_API mcp_status mcp_server_stop(mcp_server* server);

/**
 * @brief The port mcp_server_run_http() listens on.
 *
 * @details @p port receives the port, or 0 while the server does not listen.
 */
MCP_API mcp_status mcp_server_bound_port(mcp_server* server, uint16_t* port);

/**
 * @brief Tells the clients subscribed to @p uri that the resource changed.
 *
 * @details Blocks until the notification is queued. Call it from any thread but the event loop.
 */
MCP_API mcp_status mcp_server_notify_resource_updated(mcp_server* server, const char* uri);

/**
 * @brief Adds a text content block to a tool's result, a text content to a resource's, or a user
 *        message to a prompt's.
 */
MCP_API mcp_status mcp_ctx_add_text(mcp_ctx* ctx, const char* text);

/**
 * @brief Sets a tool result's structured content.
 *
 * @details @p json is a JSON object. Without text set, its text form is added as a text content
 * block.
 */
MCP_API mcp_status mcp_ctx_set_structured(mcp_ctx* ctx, const char* json);

/**
 * @brief Fails the request.
 *
 * @details A tool's result becomes an error result with @p message as its text. A resource or
 * prompt request is answered with a JSON-RPC error carrying @p message.
 */
MCP_API mcp_status mcp_ctx_set_error(mcp_ctx* ctx, const char* message);

/**
 * @brief Whether the client cancelled the request or it is otherwise over.
 * @return 1 or 0.
 */
MCP_API int mcp_ctx_is_cancelled(const mcp_ctx* ctx);

/**
 * @brief Reports progress to the client and returns once the notification is sent.
 *
 * @details Sends nothing, and returns MCP_OK, when the request carries no progress token. A
 * @p total of zero or less means the total is unknown; @p message may be NULL. @p progress and
 * @p total are finite: an infinity or a NaN returns MCP_INVALID_ARGUMENT.
 */
MCP_API mcp_status mcp_ctx_report_progress(mcp_ctx* ctx, double progress, double total,
                                           const char* message);

/**
 * @brief Sends a log message to the client and returns once it is sent or filtered out.
 *
 * @details In a session older than 2026-07-28 the level the client set with logging/setLevel
 * filters the message, and every level passes until it does. In a 2026-07-28 session the request's
 * log level filters it, and nothing is sent when the request has none. A filtered message returns
 * MCP_OK. A message sent arrives before the request's result. @p logger may be NULL; @p message is
 * sent as the notification's data, a JSON string.
 *
 * @deprecated Protocol revision 2026-07-28 deprecates logging (SEP-2577).
 */
MCP_C_DEPRECATED(
    "SEP-2577: Logging is deprecated since protocol revision 2026-07-28; earliest "
    "removal: first revision released on or after 2027-07-28; log to stderr on "
    "stdio and use OpenTelemetry for observability")
MCP_API mcp_status mcp_ctx_log(mcp_ctx* ctx, mcp_log_level level, const char* logger,
                               const char* message);

/**
 * @brief Asks the user a question through the client's form and waits for the answer.
 *
 * @details On MCP_OK, @p action says what the user did. MCP_ABANDONED means the request is over:
 * return from the callback. MCP_UNSUPPORTED, MCP_NO_ANSWER, MCP_INVALID_ANSWER and MCP_BUSY leave
 * the request going on. The wait counts against mcp_server_set_max_waiting() and lasts at most
 * mcp_server_set_question_timeout_ms().
 *
 * @p message is shown to the user. @p requested_schema_json is a JSON Schema object whose
 * properties are strings, numbers, integers, booleans or enumerations; another schema returns
 * MCP_INVALID_ARGUMENT with nothing sent. @p content_json receives the form's content for
 * MCP_ELICIT_ACCEPT, a JSON object checked against the schema, to free with mcp_string_free();
 * it is NULL otherwise.
 */
MCP_API mcp_status mcp_ctx_elicit_form(mcp_ctx* ctx, const char* message,
                                       const char* requested_schema_json, mcp_elicit_action* action,
                                       char** content_json);

/* ---------------------------------------------------------------------------------------- */

/** @brief An MCP client. */
typedef struct mcp_client mcp_client;

/** @brief The result of a tools/call. */
typedef struct mcp_tool_result mcp_tool_result;

/** @brief An elicitation request that a client callback answers. */
typedef struct mcp_elicitation mcp_elicitation;

/**
 * @brief Receives a notification from the server.
 *
 * @details Runs on the client's event loop thread, so it must return quickly. A blocking call on
 * the same client from it returns MCP_WRONG_THREAD.
 *
 * @param params_json The notification's params as the server sent them, which the SDK does not
 *                    check to be a JSON object; "{}" when it has none.
 */
typedef void (*mcp_notification_fn)(const char* method, const char* params_json, void* user_data);

/**
 * @brief Receives a log message from the server.
 *
 * @details Runs on the client's event loop thread, before the result of the request that logged
 * it, so it must return quickly. A blocking call on the same client from it returns
 * MCP_WRONG_THREAD. A message whose level is none of the MCP levels is not delivered.
 *
 * @param logger    NULL when the message names none.
 * @param data_json The message's data, any JSON value.
 */
typedef void (*mcp_log_fn)(mcp_log_level level, const char* logger, const char* data_json,
                           void* user_data);

/**
 * @brief Answers a form elicitation with mcp_elicitation_accept(), mcp_elicitation_decline() or
 *        mcp_elicitation_cancel().
 *
 * @details Runs on a callback thread of the client, one request at a time, and may block while the
 * user answers; the client's other calls go on. @p request is valid until the callback returns. A
 * callback that returns without answering answers the server with an error; in a 2026-07-28
 * session, where the question comes in the result of one of the client's calls, that call fails
 * instead.
 *
 * @param requested_schema_json The JSON Schema of the form.
 */
typedef void (*mcp_elicitation_fn)(mcp_elicitation* request, const char* message,
                                   const char* requested_schema_json, void* user_data);

/**
 * @brief Creates a client that starts a server process and talks to it over its standard input
 *        and output.
 *
 * @details On POSIX systems the first connect that starts a server process sets the program's
 * SIGPIPE to ignored, when it is at its default, and does not put it back: a write to a server
 * that has exited then fails instead of ending the program.
 *
 * @param argv   The command and its arguments, ending with NULL; argv[0] is the program. They are
 *               not checked for UTF-8: a POSIX system takes them as they are when the client
 *               connects, and Windows takes them as UTF-8.
 * @param client Receives the new client, to destroy with mcp_client_destroy().
 */
MCP_API mcp_status mcp_client_create_stdio(const char* const* argv, mcp_client** client);

/**
 * @brief Creates a client of the Streamable HTTP server at @p url.
 *
 * @details @p url starts with "http://" or "https://", names a host, and holds no credentials, space
 * or control character; another one returns MCP_INVALID_ARGUMENT. A NULL @p bearer_token sends no
 * Authorization header; one with a control
 * character other than tab returns MCP_INVALID_ARGUMENT. @p client receives the new client, to
 * destroy with mcp_client_destroy().
 */
MCP_API mcp_status mcp_client_create_http(const char* url, const char* bearer_token,
                                          mcp_client** client);

/**
 * @brief Closes the client, waits for its callbacks to return, and frees it.
 *
 * @details Returns MCP_WRONG_THREAD from one of the client's own callbacks. While it runs, no
 * other thread may be in a call on the client or start one, the client's own callbacks aside:
 * close the client with mcp_client_close(), which ends the calls in progress, let them return,
 * and destroy it then.
 */
MCP_API mcp_status mcp_client_destroy(mcp_client* client);

/**
 * @brief Sets how long each request waits for its answer, the user's time to answer a question
 *        included. Call it before connecting.
 *
 * @details @p timeout_ms is at least 1. Unless set, ClientOptions::request_timeout's default
 * applies.
 */
MCP_API mcp_status mcp_client_set_request_timeout_ms(mcp_client* client, uint32_t timeout_ms);

/** @brief Routes the client's deprecation notices to @p fn; NULL silences them. Call it before
 *         connecting. */
MCP_API mcp_status mcp_client_on_deprecation(mcp_client* client, mcp_deprecation_fn fn,
                                             void* user_data);

/**
 * @brief Calls @p fn for each notification named @p method. Call it before connecting.
 *
 * @details "notifications/message" returns MCP_INVALID_ARGUMENT, since mcp_client_on_log()
 * receives it, and so does "notifications/cancelled", which the client handles itself.
 */
MCP_API mcp_status mcp_client_on_notification(mcp_client* client, const char* method,
                                              mcp_notification_fn fn, void* user_data);

/**
 * @brief Calls @p fn for each log message. Call it before connecting.
 *
 * @deprecated Protocol revision 2026-07-28 deprecates logging (SEP-2577).
 */
MCP_C_DEPRECATED(
    "SEP-2577: Logging is deprecated since protocol revision 2026-07-28; earliest "
    "removal: first revision released on or after 2027-07-28; log to stderr on "
    "stdio and use OpenTelemetry for observability")
MCP_API mcp_status mcp_client_on_log(mcp_client* client, mcp_log_fn fn, void* user_data);

/**
 * @brief Answers the server's form elicitations with @p fn, and declares the capability.
 *
 * @details Call it before connecting.
 */
MCP_API mcp_status mcp_client_on_elicitation(mcp_client* client, mcp_elicitation_fn fn,
                                             void* user_data);

/**
 * @brief Chooses the protocol revision the client speaks. Call it before connecting.
 *
 * @details @p protocol is one of:
 * - NULL, the default: the client asks the server with server/discover, and starts a session
 *   with initialize when the server does not answer as a 2026-07-28 server does. A server that
 *   ends when it receives server/discover fails the connect.
 * - "legacy": the client sends no server/discover and starts a session older than 2026-07-28
 *   with initialize.
 * - A revision the SDK supports, such as "2025-06-18" or "2026-07-28": the client asks for that
 *   revision, and "2026-07-28" never falls back to initialize.
 *
 * Another string returns MCP_INVALID_ARGUMENT.
 */
MCP_API mcp_status mcp_client_set_protocol(mcp_client* client, const char* protocol);

/**
 * @brief Connects to the server, with the protocol mcp_client_set_protocol() chose.
 *
 * @details @p name and @p version go into the client's implementation info. A connect that
 * failed can be made again, after a change to what is set before connecting if one is needed; a
 * client that mcp_client_close() closed stays closed.
 */
MCP_API mcp_status mcp_client_connect(mcp_client* client, const char* name, const char* version);

/**
 * @brief Asks the server for log messages of @p level and more severe ones.
 *
 * @details In a session older than 2026-07-28 it sends logging/setLevel and waits for the answer.
 * In a 2026-07-28 session it sends nothing, and every later request carries the level.
 *
 * @deprecated Protocol revision 2026-07-28 deprecates logging (SEP-2577).
 */
MCP_C_DEPRECATED(
    "SEP-2577: Logging is deprecated since protocol revision 2026-07-28; earliest "
    "removal: first revision released on or after 2027-07-28; log to stderr on "
    "stdio and use OpenTelemetry for observability")
MCP_API mcp_status mcp_client_set_log_level(mcp_client* client, mcp_log_level level);

/**
 * @brief Pings the server.
 *
 * @details In a 2026-07-28 session, which has no ping, it returns MCP_REQUEST_ERROR with code
 * -32601 without sending anything.
 */
MCP_API mcp_status mcp_client_ping(mcp_client* client);

/**
 * @brief Calls a tool and waits for its result.
 *
 * @details A tool that fails returns MCP_OK with a result whose mcp_tool_result_is_error() is 1.
 * @p arguments_json is a JSON object, or NULL for none. @p result receives the result, to free
 * with mcp_tool_result_free().
 */
MCP_API mcp_status mcp_client_call_tool(mcp_client* client, const char* name,
                                        const char* arguments_json, mcp_tool_result** result);

/** @brief 1 when the tool reported an error, 0 otherwise. */
MCP_API int mcp_tool_result_is_error(const mcp_tool_result* result);

/** @brief The number of text content blocks in the result. */
MCP_API size_t mcp_tool_result_text_count(const mcp_tool_result* result);

/**
 * @brief The text of a text content block.
 * @return NULL when @p index is not below mcp_tool_result_text_count(). Valid until the result is
 *         freed. A text that holds U+0000 ends there; mcp_tool_result_json() has all of it.
 */
MCP_API const char* mcp_tool_result_text(const mcp_tool_result* result, size_t index);

/**
 * @brief The result's structured content as JSON text.
 * @return NULL when it has none. Valid until the result is freed.
 */
MCP_API const char* mcp_tool_result_structured(const mcp_tool_result* result);

/**
 * @brief The whole result as JSON text.
 *
 * @details It is the result as the SDK read it, not the text the server sent: members the SDK's
 * types do not hold are left out, such as the annotations of a content block or a member that an
 * extension adds.
 *
 * @return Valid until the result is freed.
 */
MCP_API const char* mcp_tool_result_json(const mcp_tool_result* result);

/** @brief Frees a tool result. NULL is ignored. */
MCP_API void mcp_tool_result_free(mcp_tool_result* result);

/**
 * @brief Lists one page of the server's tools.
 *
 * @details @p cursor is NULL for the first page, or the previous page's "nextCursor".
 * @p result_json receives the tools/list result as the SDK read it (see mcp_tool_result_json()).
 */
MCP_API mcp_status mcp_client_list_tools(mcp_client* client, const char* cursor, char** result_json);

/** @brief Lists one page of the server's resources, as mcp_client_list_tools() does tools. */
MCP_API mcp_status mcp_client_list_resources(mcp_client* client, const char* cursor,
                                             char** result_json);

/** @brief Lists one page of the server's prompts, as mcp_client_list_tools() does tools. */
MCP_API mcp_status mcp_client_list_prompts(mcp_client* client, const char* cursor, char** result_json);

/**
 * @brief Reads a resource.
 * @details @p result_json receives the resources/read result as the SDK read it (see
 * mcp_tool_result_json()).
 */
MCP_API mcp_status mcp_client_read_resource(mcp_client* client, const char* uri, char** result_json);

/**
 * @brief Gets a prompt.
 *
 * @details @p arguments_json is a JSON object of strings, or NULL for none. @p result_json receives
 * the prompts/get result as the SDK read it (see mcp_tool_result_json()).
 */
MCP_API mcp_status mcp_client_get_prompt(mcp_client* client, const char* name,
                                         const char* arguments_json, char** result_json);

/**
 * @brief Closes the connection, from any thread.
 *
 * @details Calls waiting for an answer return MCP_TRANSPORT_ERROR, also while the client waits
 * for its own elicitation callback, and so does an mcp_client_connect() in progress.
 */
MCP_API mcp_status mcp_client_close(mcp_client* client);

/**
 * @brief Accepts the form with @p content_json.
 *
 * @details Returns MCP_INVALID_ANSWER, answering nothing, when the content does not match the
 * requested schema, so the callback can ask the user again or decline. @p content_json is a JSON
 * object.
 */
MCP_API mcp_status mcp_elicitation_accept(mcp_elicitation* request, const char* content_json);

/** @brief Declines the form. */
MCP_API mcp_status mcp_elicitation_decline(mcp_elicitation* request);

/** @brief Cancels the form. */
MCP_API mcp_status mcp_elicitation_cancel(mcp_elicitation* request);

#ifdef __cplusplus
}
#endif
