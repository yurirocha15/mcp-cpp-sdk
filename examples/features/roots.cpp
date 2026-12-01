/// @file roots.cpp
/// @brief Demonstrates client roots and server root discovery.
///
/// This example shows:
/// - A client declaring root URIs via client.set_roots()
/// - A client registering a handler for roots/list requests via on_roots_list()
/// - A client changing its roots with set_roots(roots), which a 2026-07-28 server learns from the
///   next request it makes
/// - A client in a session of 2025-11-25 sending notifications/roots/list_changed with
///   set_roots(roots, true), and a server hearing it through on_roots_list_changed()
/// - A server tool that calls ctx.request_roots() to discover client roots
/// - The server displaying discovered roots
/// - Loopback communication via MemoryTransport
///
/// Roots are a deprecated feature in protocol revision 2026-07-28: the specification keeps them
/// but advises new implementations against adopting them (its deprecated features registry
/// suggests passing directories or files in tool parameters, resource URIs or server
/// configuration). They still work. In a 2026-07-28 session the server asks for the roots with an
/// input_required result, and the client's roots handler answers on the retry of the tools/call.

#include <mcp/client/client.hpp>
#include <mcp/core/async.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/memory.hpp>

#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace asio = boost::asio;

int main() {
    try {
        using namespace mcp;

        asio::io_context io_ctx;
        bool client_ok = false;

        ServerCapabilities server_caps;
        server_caps.tools = ServerCapabilities::ToolsCapability{};

        Implementation server_info;
        server_info.name = "roots-server";
        server_info.version = "1.0.0";

        Server server(server_info, server_caps);

        // ========== TOOL REGISTRATION ==========
        nlohmann::json tool_schema = {
            {"type", "object"},
            {"properties", nlohmann::json::object()},
            {"required", nlohmann::json::array()},
        };

        server.add_tool<nlohmann::json, nlohmann::json>(
            "discover_roots", "Discovers and displays the client's declared root URIs", tool_schema,
            [](Context& ctx, const nlohmann::json&) -> Task<nlohmann::json> {
                std::cout << "Tool: Requesting roots from client\n";

                try {
                    auto roots_result = co_await ctx.request_roots();

                    std::cout << "Tool: Received " << roots_result.roots.size() << " root(s)\n";

                    std::string output = "Discovered roots:\n";
                    for (const auto& root : roots_result.roots) {
                        std::cout << "Tool:   - URI: " << root.uri;
                        if (root.name) {
                            std::cout << " (name: " << *root.name << ")";
                        }
                        std::cout << "\n";

                        output += "  - " + root.uri;
                        if (root.name) {
                            output += " (" + *root.name + ")";
                        }
                        output += '\n';
                    }

                    co_return nlohmann::json{
                        {
                            "content",
                            nlohmann::json::array({nlohmann::json{{"type", "text"}, {"text", output}}}),
                        },
                        {"isError", false},
                    };
                } catch (const std::exception& e) {
                    std::cout << "Tool: Error requesting roots: " << e.what() << "\n";
                    std::string error_msg = "Error: " + std::string(e.what());
                    co_return nlohmann::json{
                        {
                            "content",
                            nlohmann::json::array({
                                nlohmann::json{
                                    {"type", "text"},
                                    {"text", error_msg},
                                },
                            }),
                        },
                        {"isError", true},
                    };
                }
            });

        // ========== TRANSPORT & RUN ==========
        auto [client_transport, server_transport] =
            mcp::make_memory_transport_pair(io_ctx.get_executor());

        asio::co_spawn(
            io_ctx,
            [&]() -> Task<void> {
                try {
                    co_await server.run(server_transport, io_ctx.get_executor());
                } catch (const std::exception& e) {
                    std::cerr << "Server error: " << e.what() << "\n";
                }
            },
            asio::detached);

        asio::co_spawn(
            io_ctx,
            [&]() -> Task<void> {
                try {
                    std::cout << "Client: Creating client\n";
                    mcp::Client client(client_transport, io_ctx.get_executor());

                    // Declare roots that the client can access
                    std::vector<Root> client_roots = {
                        Root{.uri = "file:///workspace/", .name = "Workspace"},
                        Root{.uri = "mcp://docs/", .name = "Documentation"},
                    };

                    std::cout << "Client: Setting " << client_roots.size() << " root(s)\n";
                    for (const auto& root : client_roots) {
                        std::cout << "Client:   - " << root.uri;
                        if (root.name) {
                            std::cout << " (" << *root.name << ")";
                        }
                        std::cout << "\n";
                    }
                    client.set_roots(client_roots);

                    Implementation client_info;
                    client_info.name = "roots-client";
                    client_info.version = "1.0.0";

                    std::cout << "Client: Connecting to server\n";
                    {
                        auto init_result = co_await client.connect(client_info, ClientCapabilities{});
                        // serverInfo is optional: a server may leave it out.
                        if (init_result.serverInfo) {
                            std::cout << "Client: Connected to " << init_result.serverInfo->name
                                      << "\n";
                        }
                    }

                    std::cout << "Client: Calling discover_roots tool\n";
                    auto result = co_await client.call_tool("discover_roots", nlohmann::json::object());

                    std::cout << "Client: Tool completed\n";
                    if (result.isError.value_or(false)) {
                        throw std::runtime_error("the tool could not discover the roots");
                    }
                    std::cout << "Client: Result has " << result.content.size()
                              << " content block(s)\n";
                    for (const auto& content_block : result.content) {
                        if (const auto* text_content = std::get_if<mcp::TextContent>(&content_block)) {
                            std::cout << "Client: Result:\n" << text_content->text << "\n";
                        }
                    }

                    // A 2026-07-28 session has no roots change notification: the server learns
                    // the roots from each request.
                    client.set_roots({Root{.uri = "file:///workspace/", .name = "Workspace"}});
                    std::cout << "Client: Changed the roots\n";
                    auto changed =
                        co_await client.call_tool("discover_roots", nlohmann::json::object());
                    std::cout << "Client: Tool completed again with " << changed.content.size()
                              << " content block(s)\n";
                    for (const auto& content_block : changed.content) {
                        if (const auto* text_content = std::get_if<mcp::TextContent>(&content_block)) {
                            std::cout << "Client: Result:\n" << text_content->text << "\n";
                        }
                    }
                    if (mcp::result_text(changed).find("mcp://docs/") != std::string::npos) {
                        throw std::runtime_error("the server still lists the removed root");
                    }

                    std::cout << "Client: Closing connection\n";
                    client.close();

                    // A second server and client, in a session of 2025-11-25, which has the
                    // notification.
                    // docs-begin: roots-changed
                    std::atomic<int> changes{0};
                    Server notified_server("notified-server", "1.0.0");
                    notified_server.on_roots_list_changed(
                        [&changes](std::string_view /*principal*/) { ++changes; });
                    auto [notified_client_transport, notified_server_transport] =
                        mcp::make_memory_transport_pair(io_ctx.get_executor());
                    asio::co_spawn(
                        io_ctx,
                        [&]() -> Task<void> {
                            try {
                                co_await notified_server.run(notified_server_transport,
                                                             io_ctx.get_executor());
                            } catch (const std::exception& e) {
                                std::cerr << "Server error: " << e.what() << "\n";
                            }
                        },
                        asio::detached);

                    ClientOptions legacy_options;
                    legacy_options.protocol = ClientProtocol::legacy();
                    mcp::Client legacy_client(notified_client_transport, io_ctx.get_executor(),
                                              legacy_options);
                    // The listChanged flag lets set_roots(roots, true) notify the server.
                    ClientCapabilities legacy_caps;
                    legacy_caps.roots = ClientCapabilities::RootsCapability{.listChanged = true};
                    co_await legacy_client.connect(client_info, legacy_caps);

                    legacy_client.set_roots({Root{.uri = "file:///other/", .name = "Other"}}, true);
                    // docs-end: roots-changed
                    // The server handles messages in the order they arrive, so the answer to a
                    // ping shows that it has handled the notification.
                    co_await legacy_client.ping();
                    std::cout << "Server: Heard " << changes.load() << " roots change\n";
                    if (changes.load() != 1) {
                        throw std::runtime_error("the server did not hear exactly one roots change");
                    }
                    legacy_client.close();

                    asio::steady_timer shutdown_timer(io_ctx.get_executor());
                    shutdown_timer.expires_after(std::chrono::milliseconds(100));
                    co_await shutdown_timer.async_wait(asio::use_awaitable);
                    client_ok = true;
                    io_ctx.stop();

                } catch (const std::exception& e) {
                    std::cerr << "Client error: " << e.what() << "\n";
                    io_ctx.stop();
                }
            },
            asio::detached);

        io_ctx.run();

        if (!client_ok) {
            std::cerr << "Example failed\n";
            return EXIT_FAILURE;
        }
        std::cout << "Example completed successfully\n";
        return EXIT_SUCCESS;

    } catch (const std::exception& e) {
        std::cerr << "Exception: " << e.what() << "\n";
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Unknown exception\n";
        return EXIT_FAILURE;
    }
}
