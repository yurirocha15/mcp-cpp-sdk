// A fixed request workload for instruction counting (scripts/ir_gate.py).
//
//   mcp-request-workload <group> <iterations>
//
// Connects a client to a server that has one echo tool and calls the tool <iterations> times. The
// HTTP server runs on an event loop thread of its own, as Server::run_http() does; everything else
// runs on the main thread. The group picks the transport and the protocol:
//
//   memory         the memory transport, the protocol the client picks
//   memory_legacy  the memory transport, 2025-11-25
//   http           Streamable HTTP over loopback, the protocol the client picks
//   http_legacy    Streamable HTTP over loopback, 2025-11-25
//
// Counting the instructions of two runs with different iteration counts and dividing the difference
// gives the cost of one call without the start-up. Uses only the public API.
//
// Prints a fingerprint of the group, the tool and its arguments, so that two builds are only
// compared on the same workload, and the number of answers that echo the argument, so that a call
// that fails is not counted as a cheap one.

#include <mcp/client/client.hpp>
#include <mcp/core/async.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/http_client.hpp>
#include <mcp/transport/http_session_manager.hpp>
#include <mcp/transport/memory.hpp>

#include <nlohmann/json.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <variant>

namespace {

namespace asio = boost::asio;
using nlohmann::json;

const std::string g_TOOL = "echo";
const std::string g_MESSAGE = "a line of text of about the size of a short tool argument";

json echo_schema() {
    return {{"type", "object"},
            {"properties", {{"message", {{"type", "string"}}}}},
            {"required", json::array({"message"})}};
}

void add_echo_tool(mcp::Server& server) {
    server.add_tool(g_TOOL, "Returns its message", echo_schema(), [](const json& arguments) -> json {
        return {{"content", json::array({{{"type", "text"},
                                          {"text", arguments.at("message").get<std::string>()}}})}};
    });
}

// Holds no std::string across a co_await: GCC 11 corrupts them in coroutine frames (Known Issues in
// docs/contributing.rst).
mcp::Task<std::size_t> call(mcp::Client& client, unsigned long iterations) {
    co_await client.connect("request-workload-client", "1.0.0");
    const json arguments{{"message", g_MESSAGE}};
    std::size_t echoed = 0;
    for (unsigned long i = 0; i < iterations; ++i) {
        const auto result = co_await client.call_tool(g_TOOL, arguments);
        const auto* text =
            result.content.empty() ? nullptr : std::get_if<mcp::TextContent>(&result.content.front());
        echoed += text != nullptr && text->text == g_MESSAGE ? 1 : 0;
    }
    client.close();
    co_return echoed;
}

std::size_t run(const std::string& group, unsigned long iterations) {
    const bool http = group == "http" || group == "http_legacy";
    const bool legacy = group == "memory_legacy" || group == "http_legacy";
    mcp::ClientOptions options;
    if (legacy) {
        options.protocol = mcp::ClientProtocol::legacy();
    }

    mcp::ServerCapabilities capabilities;
    capabilities.tools = mcp::ServerCapabilities::ToolsCapability{};
    mcp::Server server(mcp::Implementation{"request-workload-server", "1.0.0"}, capabilities);
    add_echo_tool(server);
    // Declared after the server, so the handlers it still holds at the end are destroyed first.
    asio::io_context io;
    asio::io_context server_io;
    std::unique_ptr<mcp::StreamableHttpSessionManager> manager;
    std::thread server_thread;
    std::shared_ptr<mcp::ITransport> client_transport;
    if (http) {
        manager = std::make_unique<mcp::StreamableHttpSessionManager>(server_io.get_executor(),
                                                                      "127.0.0.1", 0, server);
        asio::co_spawn(server_io, manager->listen(), [](const std::exception_ptr&) {});
        server_thread = std::thread([&server_io] { server_io.run(); });
        client_transport = std::make_shared<mcp::HttpClientTransport>(
            io.get_executor(), "http://127.0.0.1:" + std::to_string(manager->port()) + "/mcp");
    } else {
        auto [server_transport, transport] = mcp::make_memory_transport_pair(io.get_executor());
        client_transport = transport;
        asio::co_spawn(
            io,
            [&server, server_transport = server_transport, &io]() -> mcp::Task<void> {
                co_await server.run(server_transport, io.get_executor());
            },
            [](const std::exception_ptr&) {});
    }

    mcp::Client client(client_transport, io.get_executor(), options);
    std::size_t echoed = 0;
    std::exception_ptr failure;
    asio::co_spawn(io, call(client, iterations),
                   [&](const std::exception_ptr& error, std::size_t count) {
                       failure = error;
                       echoed = count;
                       io.stop();
                   });
    io.run();
    if (manager) {
        manager->close();
        server_thread.join();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    return echoed;
}

std::uint64_t fnv1a(std::uint64_t hash, const std::string& text) {
    for (const unsigned char byte : text) {
        hash = (hash ^ byte) * 0x100000001B3ULL;
    }
    return hash;
}

std::uint64_t fingerprint(const std::string& group) {
    std::uint64_t hash = fnv1a(0xCBF29CE484222325ULL, group);
    hash = fnv1a(hash, g_TOOL);
    hash = fnv1a(hash, echo_schema().dump());
    return fnv1a(hash, g_MESSAGE);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <memory|memory_legacy|http|http_legacy> <iterations>\n",
                     argv[0]);
        return 2;
    }
    const std::string group = argv[1];
    if (group != "memory" && group != "memory_legacy" && group != "http" && group != "http_legacy") {
        // scripts/ir_gate.py reads 2 as a group this build does not have.
        std::fprintf(stderr, "unknown group %s\n", group.c_str());
        return 2;
    }
    try {
        const auto iterations = std::stoul(argv[2]);
        const auto echoed = run(group, iterations);
        if (echoed != iterations) {
            std::fprintf(stderr, "workload failed: %zu of %lu calls echoed the message\n", echoed,
                         iterations);
            return 1;
        }
        std::printf("fingerprint %016llx valid %zu\n",
                    static_cast<unsigned long long>(fingerprint(group)), echoed);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "workload failed: %s\n", error.what());
        return 1;
    }
    return 0;
}
