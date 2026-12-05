/// @file tls_server.cpp
/// @brief Serves an MCP server over https, and asks clients for a certificate when told to.
///
/// Usage: example-feature-tls-server [CERT_FILE KEY_FILE [CLIENT_CA_FILE]]
///
/// This example shows:
/// - run_http() ending TLS itself, with the server's certificate chain and key read from PEM files
/// - Mutual TLS: with CLIENT_CA_FILE, a client must show a certificate that authority issued
/// - Renewal: a changed certificate file serves the connections accepted afterwards, no restart
///
/// Without the files it says what to pass and stops.

#include <mcp/core/async.hpp>
#include <mcp/mcp.hpp>
#include <mcp/transport/http_session_manager.hpp>
#include <mcp/transport/tls.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>

// ========== RELOAD ==========
/// Checks the certificate file once a minute and, once it has changed, serves the new certificate
/// to the connections accepted from then on.
class CertificateReloader {
   public:
    explicit CertificateReloader(const mcp::TlsServerOptions& tls) : tls_(tls) {}

    void start(mcp::StreamableHttpSessionManager& http) {
        timer_.emplace(boost::asio::make_strand(http.get_executor().get()));
        boost::asio::co_spawn(timer_->get_executor(), watch(http), boost::asio::detached);
    }

    /// Ends the watch, whose waiting timer would keep the event loop running after the shutdown.
    void stop() {
        boost::asio::post(timer_->get_executor(), [this] {
            stopping_ = true;
            timer_->cancel();
        });
    }

   private:
    mcp::Task<void> watch(mcp::StreamableHttpSessionManager& http) {
        auto loaded = std::filesystem::last_write_time(tls_.certificate_chain_file);
        while (!stopping_) {
            timer_->expires_after(std::chrono::minutes(1));
            boost::system::error_code ignored;
            co_await timer_->async_wait(
                boost::asio::redirect_error(boost::asio::use_awaitable, ignored));
            std::error_code unreadable;
            const auto written =
                std::filesystem::last_write_time(tls_.certificate_chain_file, unreadable);
            if (stopping_ || unreadable || written == loaded) {
                continue;
            }
            try {
                http.set_tls(tls_);
                loaded = written;
            } catch (const mcp::TlsConfigError& error) {
                // Such as a renewal written halfway: the current certificate stays in use.
                std::cerr << "Keeping the current certificate: " << error.what() << "\n";
            }
        }
    }

    const mcp::TlsServerOptions& tls_;
    std::optional<boost::asio::steady_timer> timer_;
    bool stopping_{false};
};
// ========== END RELOAD ==========

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cout << "Pass CERT_FILE KEY_FILE [CLIENT_CA_FILE] to serve https on port 8443\n";
        return 0;
    }

    mcp::Server server("tls-server", "1.0.0");
    server.add_tool("greet", "Greets someone by name",
                    mcp::tool_params({{"name", "string", "Who to greet"}}),
                    [](const nlohmann::json& args) -> nlohmann::json {
                        return "Hello, " + args.at("name").get<std::string>() + "!";
                    });

    // ========== TLS SETTINGS ==========
    mcp::TlsServerOptions tls;
    tls.certificate_chain_file = argv[1];  // the certificate, then its intermediates
    tls.private_key_file = argv[2];
    if (argc > 3) {
        tls.client_auth = mcp::TlsServerOptions::ClientAuth::eRequired;
        tls.client_ca_files = {argv[3]};
    }
    // ========== END TLS SETTINGS ==========

    try {
        // ========== SERVE ==========
        CertificateReloader reloader(tls);
        mcp::HttpRunOptions options;
        options.configure = [&](mcp::StreamableHttpSessionManager& http) {
            http.set_tls(tls);
            reloader.start(http);
        };
        options.on_drain_start = [&reloader] { reloader.stop(); };
        server.run_http("0.0.0.0", 8443, options);
        // ========== END SERVE ==========
    } catch (const mcp::TlsConfigError& error) {
        std::cerr << error.what() << "\n";
        return 1;
    }
    return 0;
}
