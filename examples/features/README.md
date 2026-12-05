# MCP C++ SDK Feature Examples

These examples demonstrate features of the MCP C++ SDK. Each example is self-contained and non-interactive. Most examples use loopback or other in-process test-friendly patterns so they remain fast and deterministic in CI.

## Quick Start

### Build All Examples

```bash
python scripts/build.py --examples
```

### Run All Examples

```bash
cd build/release
for exe in example-feature-*; do
    echo "Running $exe..."
    ./$exe
done
```

### Run Individual Examples

```bash
./build/release/example-feature-progress-cancellation
./build/release/example-feature-middleware
./build/release/example-feature-oauth-flow
# ... etc
```

## Feature Examples

### 1. Progress & Cancellation (`progress_cancellation.cpp`)

**What it demonstrates:**
- `ctx.report_progress()` for real-time progress updates
- `ctx.is_cancelled()` for cancellation detection
- Client-side cancellation requests; in a 2026-07-28 session the cancelled call fails with `mcp::constants::jsonrpc::g_REQUEST_CANCELLED`
- `RequestOptions::log_level` asking for the log messages of one request

**Key APIs:**
- `Context::report_progress(current, total, message)`
- `Context::is_cancelled()`
- `RequestOptions::log_level`

**Run:** `./build/release/example-feature-progress-cancellation`

**Expected output:** Progress percentages up to 30%, the cancellation, and the log messages received

---

### 2. Notifications & Subscriptions (`notifications_subscriptions.cpp`)

**What it demonstrates:**
- `client.listen()` opening a `subscriptions/listen` stream (protocol revision 2026-07-28) for the notifications the client wants
- `Subscription::acknowledged()` / `unhonored()` - the subset the server agrees to send
- `server.notify_tools_list_changed()`, `notify_resources_list_changed()` and `notify_resource_updated()` - sent to every open stream that asked for the type
- `Subscription::next()` reading the notifications, `close()` ending a stream from the client, and `Server::close_subscriptions()` ending streams from the server
- The `resources/subscribe` flow of the older revisions is in `legacy_protocols.cpp`

**Key APIs:**
- `Client::listen()` / `SubscriptionFilter` / `Subscription`
- `Server::notify_tools_list_changed()`
- `Server::notify_resources_list_changed()`
- `Server::notify_resource_updated()`
- `Server::close_subscriptions()`

**Run:** `./build/release/example-feature-notifications-subscriptions`

**Expected output:** the requested, acknowledged and left-out filters, the three notifications in order, and how each of the two streams ended; the example exits with a failure status if a check differs

---

### 3. Middleware (`middleware.cpp`)

**What it demonstrates:**
- `server.use()` for middleware registration
- Middleware chain execution order
- Short-circuiting requests in middleware
- Composing multiple middleware layers

**Key APIs:**
- `Server::use(middleware)`

**Run:** `./build/release/example-feature-middleware`

**Expected output:** Middleware A, B, C execution order, short-circuit demonstration

---

### 4. Completions (`completions.cpp`)

**What it demonstrates:**
- A prompt whose arguments `server.set_completion_provider()` suggests values for
- `client.complete()` for requesting completions
- CompleteResult handling
- Completing the argument of a resource template with a `ResourceTemplateReference`

**Key APIs:**
- `Server::set_completion_provider()`
- `Client::complete()`
- `ResourceTemplateReference`

**Run:** `./build/release/example-feature-completions`

**Expected output:** Completion suggestions for prompt arguments and for a resource template argument

---

### 5. Pagination (`pagination.cpp`)

**What it demonstrates:**
- `server.set_page_size()` for controlling result pagination
- Cursor-based pagination handling
- `nextCursor` in list results
- `Server::set_cache_hints()` and the `ttlMs` / `cacheScope` hints on each page
- The same cursor loop for `resources/list` and `prompts/list`

**Key APIs:**
- `Server::set_page_size()`
- `Server::set_cache_hints()`
- `Client::list_tools()` / `list_resources()` / `list_prompts()`

**Run:** `./build/release/example-feature-pagination`

**Expected output:** Paginated tool, resource and prompt lists with cursors (3 items per page)

---

### 6. Elicitation (`elicitation.cpp`)

**What it demonstrates:**
- `ctx.elicit()` for server-initiated information requests
- `client.on_elicitation()` for handling elicitation requests
- Form-based elicitation patterns, with `ElicitationSchema` building the form from typed fields and decoding the accepted content
- The client checking its answer against the requested schema before it sends it
- In a 2026-07-28 session the question reaches the client in an `input_required` result and the answer comes back with a retry of the `tools/call`; the tool and the handler are written the same way in both eras
- `ConnectResult::era` and `Server::mrtr_stats()`

**Key APIs:**
- `Context::elicit()`
- `Client::on_elicitation()`
- `ElicitationSchema` / `ElicitedContent`
- `ConnectResult`

**Run:** `./build/release/example-feature-elicitation`

**Expected output:** the session era, the elicitation request, the client's form data, and one retry that resumed the tool

---

### 7. Roots (`roots.cpp`)

**What it demonstrates:**
- `client.set_roots()` for declaring client root URIs
- `client.set_roots(roots, true)` for changing them after `connect()` and notifying the server
- `ctx.request_roots()` for server to discover client roots
- `client.on_roots_list()` for responding to roots/list
- Roots are a deprecated feature in protocol revision 2026-07-28; they still work, through a multi round-trip request

**Key APIs:**
- `Client::set_roots()`
- `Context::request_roots()`
- `Client::on_roots_list()`

**Run:** `./build/release/example-feature-roots`

**Expected output:** Client sets roots, server requests and lists them, then the client changes them and the server lists the new ones

---

### 8. Error Handling (`error_handling.cpp`)

**What it demonstrates:**
- Exception throwing from tool handlers
- Returning explicit error JSON
- Client-side error catching
- Graceful degradation patterns

**Key APIs:**
- Exception handling in async tool handlers
- `CallToolResult` with `isError` flag

**Run:** `./build/release/example-feature-error-handling`

**Expected output:** Caught exceptions, error JSON responses, graceful handling

---

### 9. Memory Transport (`transport_memory.cpp`)

**What it demonstrates:**
- `make_memory_transport_pair()` for in-process testing
- Direct `ITransport` message exchange over an in-memory bidirectional pair
- JSON-RPC frames carried through the same `read_message()` / `write_message()` API

**Key APIs:**
- `make_memory_transport_pair()`
- `ITransport::read_message()`
- `ITransport::write_message()`

**Run:** `./build/release/example-feature-transport-memory`

**Expected output:** MemoryTransport message round trips

---

### 10. Graceful Shutdown (`graceful_shutdown.cpp`)

**What it demonstrates:**
- `graceful_shutdown()` for clean server shutdown, triggered by a timer where a real server
  would use a signal (`Server::run_stdio()` and `run_http()` handle SIGINT and SIGTERM this way)
- Cancelling the watchdog timer `graceful_shutdown()` returns once the server has stopped, so
  the `io_context` ends at once instead of at the timeout
- The manual `StdioTransport` + `Server::run()` pattern

**Key APIs:**
- `mcp::graceful_shutdown()`
- `Server::run()`

**Run:** `./build/release/example-feature-graceful-shutdown`

**Expected output:** Signal handler ready, auto-triggered shutdown, clean exit

---

### 11. HTTP Server Convenience (`http_server_convenience.cpp`)

**What it demonstrates:**
- `server.run_http(host, port)` convenience API
- Comparison with manual HTTP setup
- HTTP transport for client-server communication

**Key APIs:**
- `Server::run_http()`
- `HttpClientTransport`

**Run:** `./build/release/example-feature-http-server-convenience`

**Expected output:** HTTP server started on a local port, client connects and calls tool

---

### 12. OAuth Flow (`oauth_flow.cpp`)

**What it demonstrates:**
- `OAuthAuthorizationManager` acting on a `WWW-Authenticate` challenge from a mock authorization server: discovery under a `MetadataFetchPolicy`, issuer binding, cryptographic `state`, S256 PKCE, RFC 9207 response validation, and an RFC 8707 resource-indicated code exchange
- An application-supplied consent callback standing in for a browser
- `InMemoryTokenStore` holding the acquired token
- `OAuthClientTransport` for token injection
- Token refresh on auth failures
- `make_auth_middleware()` for server-side validation
- The server-side challenge API that produces what the client acts on: one `ProtectedResourceMetadataConfig` drives the metadata route via `protected_resource_metadata_path()`, the document body via `format_protected_resource_metadata()`, and the advertised URL via `protected_resource_metadata_url()`, while `format_www_authenticate()` renders the `BearerChallengeConfig` into the 401 header

**Key APIs:**
- `OAuthAuthorizationManager`
- `AuthorizationCallback`
- `MetadataFetchPolicy`
- `OAuthClientTransport`
- `make_auth_middleware()`
- `BearerChallengeConfig` / `format_www_authenticate()`
- `ProtectedResourceMetadataConfig` / `protected_resource_metadata_path()` / `protected_resource_metadata_url()` / `format_protected_resource_metadata()`

**Build:** `python scripts/build.py --examples`

**Run:** `./build/release/example-feature-oauth-flow`

**Expected output:** OAuth discovery, token acquisition, injection, refresh on expiry

**Serving the challenge over HTTP:** this example runs over `MemoryTransport`, so it renders the 401 header itself. `StreamableHttpSessionManager` and `HttpServerTransport` send it for you; call `set_protected_resource_metadata()`, `set_bearer_token_validator()` or `set_async_bearer_token_validator()`, and `set_unauthenticated_paths()` before `listen()`. See the "Protecting a server" section of `docs/concepts/oauth.rst`.

---

### 13. Schema Validation (`schema_validation.cpp`)

**What it demonstrates:**
- Registration refusing a tool whose schema cannot be used, with `SchemaError::category()` (a misspelled `type`, a remote `$ref`)
- Arguments that break the input schema answered with an `isError` result listing the violations, without running the handler
- A `structuredContent` that breaks the tool's `outputSchema` refused by the server with `mcp::constants::jsonrpc::g_INTERNAL_ERROR`
- The client's own check of `structuredContent`, which throws `StructuredContentError`, against a server whose output check is turned off
- `Server::tool_validation_stats()`

**Key APIs:**
- `mcp::SchemaError`
- `Server::add_tool()` with an output schema
- `ToolValidationOptions` / `Server::set_tool_validation()`
- `ClientOptions::validate_tool_schemas` / `StructuredContentError`

**Run:** `./build/release/example-feature-schema-validation`

**Expected output:** one `[ok]` line per check and `All checks passed`; the example exits with a failure status if any check differs

---

### 14. Modern Client (`modern_client.cpp`)

**What it demonstrates:**
- `Client::connect()` with the default `ClientProtocol::automatic()`, which speaks protocol revision 2026-07-28 with a server that serves it
- `ClientOptions::on_era_decision` reporting why the client chose that era
- `ConnectResult`: `era`, `protocolVersion`, optional `serverInfo`, `instructions`, `supportedVersions`
- `RequestOptions::log_level`: a handler's log messages reach the client only for a request that sets it
- `Server::set_cache_hints()` and the `ttlMs` / `cacheScope` hints on a `tools/list` result

**Key APIs:**
- `ConnectResult`
- `RequestOptions::log_level`
- `Server::set_cache_hints()` / `CacheTarget` / `CacheHint`

**Run:** `./build/release/example-feature-modern-client`

**Expected output:** the era decision, the connect result, one log message for the call that sets a log level and none for the call that does not, and the cache hints; the example exits with a failure status if a check differs

---

### 15. Legacy Protocols (`legacy_protocols.cpp`)

**What it demonstrates:**
- This example is about the older protocol revisions (2025-11-25 and earlier), which start a session with `initialize`
- `ClientProtocol::pinned()` pinning each of the four older revisions, and `ClientProtocol::legacy()`
- `ping()`, `resources/subscribe`, `resources/unsubscribe` and `logging/setLevel`, which exist only in those revisions, with `Server::on_subscribe()` / `on_unsubscribe()`
- `ServerProtocolPolicy` and `Server::set_protocol_policy()`: legacy-only and 2026-07-28-only servers
- The same calls failing locally in a 2026-07-28 session

**Key APIs:**
- `ClientProtocol::pinned()` / `ClientProtocol::legacy()`
- `ServerProtocolPolicy` / `Server::set_protocol_policy()`
- `Client::ping()` / `subscribe_resource()` / `unsubscribe_resource()` / `set_log_level()`

**Run:** `./build/release/example-feature-legacy-protocols`

**Expected output:** one `[ok]` line per check; the example exits with a failure status if a check differs

---

### 16. Stdio Launch (`stdio_launch.cpp`)

**What it demonstrates:**
- `StdioClientTransport` launching an MCP server as a child process (the `example-server-simple` executable beside it, or the program named by the first argument)
- `StdioProcessOptions`: command, arguments, environment, working directory, and standard error captured to a callback
- Shutdown as the specification describes it: standard input closed first, then SIGTERM and SIGKILL (`TerminateProcess` on Windows) only for a server that does not exit
- `StdioClientSession`, which connects a `Client` to the launched server and starts the server again when it ends on its own

**Key APIs:**
- `StdioClientTransport` / `StdioProcessOptions` / `ProcessExit`
- `StdioClientSession` / `StdioSessionOptions`

**Run:** `./build/release/example-feature-stdio-launch`

**Expected output:** the tool's answer over each connection, the server process ending with code 0, and a success line

---

### 17. Rich Content (`rich_content.cpp`)

**What it demonstrates:**
- A tool result with text, image, audio and embedded resource blocks
- A binary resource, read as `BlobResourceContents` with base64 data
- A prompt whose messages hold text, an embedded resource and an image
- A client that reads each block by the alternative of `ContentBlock` it holds

**Key APIs:**
- `CallToolResult` / `ImageContent` / `AudioContent` / `EmbeddedResource`
- `BlobResourceContents` / `TextResourceContents`
- `GetPromptResult` / `PromptMessage`

**Run:** `./build/release/example-feature-rich-content`

**Expected output:** one `[ok]` line per check; the example exits with a failure status if a check differs

---

### 18. URL Elicitation (`url_elicitation.cpp`)

**What it demonstrates:**
- A tool that asks the user to visit a URL with `ctx.elicit()` and completes the elicitation with `ctx.notify_elicitation_complete()`
- `Server::notify_elicitation_complete()` from code outside the handler, such as the callback of the site the user visited
- A tool that throws `UrlElicitationRequired`, and a client that reads the error's elicitations with `url_elicitations_required()`
- `Client::on_elicitation_complete()` reporting each completion
- The same URL question in a 2026-07-28 session, which has no completion notification

**Key APIs:**
- `Context::elicit()` / `Context::notify_elicitation_complete()`
- `Server::notify_elicitation_complete()`
- `UrlElicitationRequired` / `url_elicitations_required()`
- `Client::on_elicitation_complete()`

**Run:** `./build/release/example-feature-url-elicitation`

**Expected output:** one `[ok]` line per check; the example exits with a failure status if a check differs

---

### 19. Legacy HTTP+SSE (`legacy_sse.cpp`)

**What it demonstrates:**
- The HTTP+SSE transport of protocol revision 2024-11-05, which the specification deprecates in favour of Streamable HTTP
- A server that serves it next to Streamable HTTP with `StreamableHttpSessionManager::set_legacy_sse()`, through `run_http()` in sync mode and on the program's event loop in async mode
- A client that connects with `Endpoint::legacy_sse()` in sync mode and with a `LegacySseClientTransport` in async mode

**Key APIs:**
- `StreamableHttpSessionManager::set_legacy_sse()` / `LegacySseOptions`
- `Endpoint::legacy_sse()` / `LegacySseClientTransport`

**Run:** `./build/release/example-feature-legacy-sse`

**Expected output:** the protocol version and the echoed text for the sync and the async client

---

### 20. TLS Client (`tls_client.cpp`)

**What it demonstrates:**
- TLS settings shared by every connection: the system's certificate authorities, and a private one from a PEM file
- An `Endpoint::http()` client whose transport uses those settings and the proxy that `HTTPS_PROXY`, `HTTP_PROXY` and `NO_PROXY` name
- The `TlsError` a failed handshake throws, nested in the `McpError` of the call

**Key APIs:**
- `TlsClientOptions` / `TlsClientContext`
- `HttpClientTransport::set_tls()` / `set_proxy()` / `ProxyOptions::from_environment()`

**Run:** `./build/release/example-feature-tls-client [URL [CA_FILE]]`

**Expected output:** without a URL, `TLS settings ready; pass an https:// URL to connect`; with one, the protocol revision of the server it connected to

---

### 21. TLS Server (`tls_server.cpp`)

**What it demonstrates:**
- `run_http()` ending TLS itself, with the server's certificate chain and key read from PEM files
- Mutual TLS: with `CLIENT_CA_FILE`, a client must show a certificate that authority issued
- Renewal: once the certificate file changes, the connections accepted afterwards get the new certificate

**Key APIs:**
- `TlsServerOptions` / `StreamableHttpSessionManager::set_tls()`, also while listening

**Run:** `./build/release/example-feature-tls-server [CERT_FILE KEY_FILE [CLIENT_CA_FILE]]`

**Expected output:** without the files, what to pass; with them, it serves https on port 8443 until stopped

---

## Common Patterns

### Loopback Pattern (Non-Interactive Testing)

Many examples use the loopback pattern for fast, deterministic testing:

```cpp
asio::io_context io_ctx;

// Create bidirectional memory transport pair
auto [server_transport, client_transport] = make_memory_transport_pair(io_ctx.get_executor());

// Run server and client in the same process
asio::co_spawn(io_ctx, server.run(server_transport, io_ctx.get_executor()), asio::detached);
asio::co_spawn(io_ctx, client_task(client_transport), asio::detached);

io_ctx.run();
```

This approach:
- Is fast (no network overhead)
- Is deterministic (no timing issues)
- Requires no external services
- Can run in CI without network access

Examples such as ``http_server_convenience.cpp`` and ``graceful_shutdown.cpp`` demonstrate transport and shutdown behavior directly instead of using ``MemoryTransport``, but they are still written to run unattended in CI.

### Async Handler Pattern

Async tool handlers with Context:

```cpp
server.add_tool<nlohmann::json, mcp::CallToolResult>("my_tool", "Description", schema,
    [](mcp::Context& ctx, nlohmann::json args) -> mcp::Task<mcp::CallToolResult> {
        co_await ctx.log_info("Starting work...");

        if (ctx.is_cancelled()) {
            co_return mcp::make_tool_error_result("Cancelled");
        }

        co_await ctx.report_progress(50, 100);
        co_return mcp::make_tool_text_result("Done");
    });
```

## Building Notes

### Build with Examples

```bash
python scripts/build.py --examples
```

### Build with Tests and Examples

```bash
python scripts/build.py --examples --test
```

## Troubleshooting

### Example hangs or times out

The examples that run a client end the `io_context` as soon as the client is done, and have a
watchdog timer (typically 10 seconds) that fails the example if something never answers. If an
example hangs or times out:
- Check for missing server/client initialization
- Verify transport is properly connected
- Check for uncaught exceptions

### Link errors

Build the mcp-cpp-sdk library first:

```bash
python scripts/init.py  # Install dependencies
python scripts/build.py --examples
```

## Next Steps

- See `docs/concepts/` for detailed explanations of each feature
- See `docs/guides/` for integration and deployment guides
- See `test/` for E2E tests using the same patterns
