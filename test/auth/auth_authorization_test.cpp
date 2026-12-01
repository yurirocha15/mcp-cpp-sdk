/**
 * @file auth_authorization_test.cpp
 * @brief Loopback tests for challenge-driven OAuth authorization and the outbound-request controls
 *        that guard it.
 *
 * These exercise the full challenge -> discovery -> authorize -> token -> replay contract against
 * loopback fixtures.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/version.hpp>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <initializer_list>
#include <map>
#include <mcp/auth/client_identity.hpp>
#include <mcp/auth/oauth.hpp>
#include <mcp/client/client.hpp>
#include <mcp/core/async.hpp>
#include <mcp/core/constants.hpp>
#include <mcp/server/server.hpp>
#include <mcp/transport/http_client.hpp>
#include <mcp/transport/http_server.hpp>
#include <mcp/transport/http_session_manager.hpp>

// Reach-in for retained-state assertions; see the header. Not a public SDK header.
#include "mcp/detail/auth/oauth_internal.hpp"
#include "mcp/detail/constants.hpp"
#include "mcp/detail/text/encoding.hpp"
#include "support/hang_guard.hpp"
#include "support/resolve_gate.hpp"
#include "support/socket_gate.hpp"
#include "support/spawn.hpp"

#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if BOOST_VERSION >= 107700
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#endif

namespace auth_authorization_test {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using json = nlohmann::json;

namespace {

/// Loopback HTTP server that answers a scripted handler and records everything it received.
///
/// `accepts()` is the socket ledger the security tests assert on: a control that refuses a target
/// must leave it at zero while this server is listening.
class LoopbackServer final {
   public:
    using Handler =
        std::function<http::response<http::string_body>(const http::request<http::string_body>&)>;

    explicit LoopbackServer(asio::io_context& io_ctx)
        : acceptor_(io_ctx, {asio::ip::make_address("127.0.0.1"), 0}) {}

    [[nodiscard]] unsigned short port() const { return acceptor_.local_endpoint().port(); }
    [[nodiscard]] std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port()); }
    [[nodiscard]] std::string origin() const { return base_url(); }

    void set_handler(Handler handler) { handler_ = std::move(handler); }

    [[nodiscard]] const std::vector<std::string>& targets() const { return targets_; }
    [[nodiscard]] const std::vector<std::string>& bodies() const { return bodies_; }
    [[nodiscard]] const std::vector<std::string>& authorizations() const { return authorizations_; }
    [[nodiscard]] const std::vector<std::string>& protocol_versions() const {
        return protocol_versions_;
    }
    [[nodiscard]] int accepts() const { return accepts_; }

    /// Serve at most `request_budget` requests, then stop. close() aborts a pending accept so the
    /// io_context always drains.
    asio::awaitable<void> serve(int request_budget) {
        for (int index = 0; index < request_budget; ++index) {
            boost::system::error_code accept_error;
            auto socket = co_await acceptor_.async_accept(
                asio::redirect_error(asio::use_awaitable, accept_error));
            if (accept_error) {
                co_return;
            }
            ++accepts_;

            beast::tcp_stream stream(std::move(socket));
            beast::flat_buffer buffer;
            http::request<http::string_body> request;
            boost::system::error_code read_error;
            co_await http::async_read(stream, buffer, request,
                                      asio::redirect_error(asio::use_awaitable, read_error));
            if (read_error) {
                co_return;
            }

            targets_.emplace_back(request.target());
            bodies_.push_back(request.body());
            authorizations_.emplace_back(request[http::field::authorization]);
            protocol_versions_.emplace_back(request["MCP-Protocol-Version"]);

            auto response = handler_(request);
            response.version(request.version());
            response.prepare_payload();
            boost::system::error_code write_error;
            co_await http::async_write(stream, response,
                                       asio::redirect_error(asio::use_awaitable, write_error));

            beast::error_code shutdown_error;
            (void)stream.socket().shutdown(asio::ip::tcp::socket::shutdown_both, shutdown_error);
        }
    }

    void close() {
        boost::system::error_code ignored;
        (void)acceptor_.close(ignored);
    }

   private:
    asio::ip::tcp::acceptor acceptor_;
    Handler handler_;
    std::vector<std::string> targets_;
    std::vector<std::string> bodies_;
    std::vector<std::string> authorizations_;
    std::vector<std::string> protocol_versions_;
    int accepts_{0};
};

http::response<http::string_body> json_response(const json& body) {
    http::response<http::string_body> response{http::status::ok, 11};
    response.set(http::field::content_type, "application/json");
    response.body() = body.dump();
    return response;
}

http::response<http::string_body> status_response(http::status status) {
    http::response<http::string_body> response{status, 11};
    response.body() = "{}";
    return response;
}

json auth_server_metadata(const std::string& base, bool iss_supported) {
    json metadata = {{"issuer", base},
                     {"authorization_endpoint", base + "/authorize"},
                     {"token_endpoint", base + "/token"},
                     {"response_types_supported", json::array({"code"})},
                     {"code_challenge_methods_supported", json::array({"S256"})}};
    if (iss_supported) {
        metadata["authorization_response_iss_parameter_supported"] = true;
    }
    return metadata;
}

json token_document() {
    return {{"access_token", "granted-access-token"},
            {"token_type", "Bearer"},
            {"refresh_token", "granted-refresh-token"},
            {"expires_in", 3600}};
}

/// Extract one query parameter from an authorization URL.
std::string query_value(const std::string& url, const std::string& name) {
    const auto response = mcp::auth::parse_authorization_response(url);
    if (name == "state") {
        return response.state.value_or("");
    }
    const auto needle = name + "=";
    auto position = url.find("?" + needle);
    if (position == std::string::npos) {
        position = url.find("&" + needle);
    }
    if (position == std::string::npos) {
        return {};
    }
    const auto start = position + needle.size() + 1;
    const auto end = url.find('&', start);
    return url.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

mcp::auth::MetadataFetchPolicy loopback_policy(const std::string& origin) {
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins.push_back(origin);
    // The narrow opt-out the loopback fixture needs; never enabled implicitly.
    policy.allow_plain_http_loopback = true;
    return policy;
}

/// Consent callback that echoes the recorded state and issuer, as a compliant server would.
mcp::auth::AuthorizationCallback echoing_callback(std::string* captured_url) {
    return [captured_url](const mcp::auth::AuthorizationRequest& request)
               -> mcp::Task<mcp::auth::AuthorizationResponse> {
        if (captured_url != nullptr) {
            *captured_url = request.authorization_url;
        }
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };
}

struct ManagerFixture {
    std::shared_ptr<mcp::auth::InMemoryTokenStore> store =
        std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    std::string authorization_url;
    int resolver_calls{0};
};

}  // namespace

TEST(AuthAuthorizationManagerTest, CompletesChallengeDiscoveryAuthorizeAndTokenExchange) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/custom/prm.json") {
            return json_response({{"resource", base + "/mcp"},
                                  {"authorization_servers", json::array({base})},
                                  {"scopes_supported", json::array({"mcp:read", "mcp:write"})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    ManagerFixture fixture;
    fixture.config.server_url = base + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server.origin());

    bool authorized = false;
    std::exception_ptr failure;
    std::optional<mcp::auth::AuthorizationRequest> record;
    std::string access_token;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store,
                                                     fixture.config,
                                                     echoing_callback(&fixture.authorization_url));
        try {
            authorized = co_await manager.try_handle_challenge(
                R"(Bearer realm="mcp", resource_metadata=")" + base + R"(/custom/prm.json")");
            record = manager.last_authorization_request();
            access_token = manager.get_access_token();
        } catch (...) {
            failure = std::current_exception();
        }
        server.close();
    });

    io_ctx.run();

    ASSERT_EQ(failure, nullptr);
    EXPECT_TRUE(authorized);
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ(record->issuer, base);
    EXPECT_TRUE(record->issuer_parameter_supported);
    EXPECT_FALSE(record->state.empty());
    EXPECT_EQ(record->code_verifier.size(), 64U);
    EXPECT_EQ(record->resource, base + "/mcp");
    EXPECT_EQ(record->scope, "mcp:read mcp:write");
    EXPECT_EQ(access_token, "granted-access-token");

    // The challenge named the metadata location, so it is fetched directly and the well-known
    // fallback is never probed.
    ASSERT_EQ(server.targets().size(), 3U);
    EXPECT_EQ(server.targets()[0], "/custom/prm.json");
    EXPECT_EQ(server.targets()[1], "/.well-known/oauth-authorization-server");
    EXPECT_EQ(server.targets()[2], "/token");

    EXPECT_NE(fixture.authorization_url.find("code_challenge_method=S256"), std::string::npos);
    EXPECT_NE(fixture.authorization_url.find("code_challenge="), std::string::npos);
    EXPECT_NE(fixture.authorization_url.find("response_type=code"), std::string::npos);
    EXPECT_EQ(query_value(fixture.authorization_url, "resource"),
              mcp::detail::percent_encode(base + "/mcp"));

    const auto& token_body = server.bodies()[2];
    EXPECT_NE(token_body.find("grant_type=authorization_code"), std::string::npos);
    EXPECT_NE(token_body.find("code=test-authorization-code"), std::string::npos);
    EXPECT_NE(token_body.find("code_verifier="), std::string::npos);
    EXPECT_NE(token_body.find("resource="), std::string::npos);
}

TEST(AuthAuthorizationManagerTest, FallsBackToWellKnownOrderWhenTheChallengeNamesNoMetadata) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/.well-known/oauth-protected-resource/mcp") {
            return status_response(http::status::not_found);
        }
        if (target == "/.well-known/oauth-protected-resource") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, false));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(4));

    ManagerFixture fixture;
    fixture.config.server_url = base + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server.origin());

    bool authorized = false;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store,
                                                     fixture.config, echoing_callback(nullptr));
        authorized = co_await manager.try_handle_challenge(R"(Bearer realm="mcp")");
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(authorized);
    ASSERT_EQ(server.targets().size(), 4U);
    // Path-based location is tried before the root one.
    EXPECT_EQ(server.targets()[0], "/.well-known/oauth-protected-resource/mcp");
    EXPECT_EQ(server.targets()[1], "/.well-known/oauth-protected-resource");
}

TEST(AuthAuthorizationManagerTest, RejectsAnIssuerMismatchBeforeExchangingTheCode) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(2));

    ManagerFixture fixture;
    fixture.config.server_url = base + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server.origin());

    std::string message;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto callback = [](const mcp::auth::AuthorizationRequest& request)
            -> mcp::Task<mcp::auth::AuthorizationResponse> {
            mcp::auth::AuthorizationResponse response;
            response.code = "test-authorization-code";
            response.state = request.state;
            // Equivalent under RFC 3986 normalization, but the comparison is not canonicalizing.
            response.iss = request.issuer + "/";
            co_return response;
        };
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store,
                                                     fixture.config, callback);
        try {
            (void)co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                        R"(/prm")");
        } catch (const std::exception& error) {
            message = error.what();
        }
        server.close();
    });

    io_ctx.run();

    EXPECT_NE(message.find("iss did not match"), std::string::npos);
    // The token endpoint was never reached.
    EXPECT_EQ(server.targets().size(), 2U);
    EXPECT_TRUE(fixture.store->load(base + "/mcp") == std::nullopt);
}

TEST(AuthAuthorizationManagerTest, RefusesAnAuthorizationServerThatDoesNotListS256) {
    // Absent means the server does not support PKCE; "plain" alone is not a method this client uses.
    for (const auto& methods : {json(nullptr), json::array({"plain"})}) {
        SCOPED_TRACE(methods.dump());
        asio::io_context io_ctx;
        LoopbackServer server(io_ctx);
        const auto base = server.base_url();

        server.set_handler([&base, &methods](const http::request<http::string_body>& request) {
            const std::string target(request.target());
            if (target == "/prm") {
                return json_response(
                    {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
            }
            if (target == "/.well-known/oauth-authorization-server") {
                auto metadata = auth_server_metadata(base, true);
                if (methods.is_null()) {
                    metadata.erase("code_challenge_methods_supported");
                } else {
                    metadata["code_challenge_methods_supported"] = methods;
                }
                return json_response(metadata);
            }
            if (target == "/token") {
                return json_response(token_document());
            }
            return status_response(http::status::not_found);
        });
        // Room for the token request too, so a missing refusal fails the assertions below.
        mcp_test::spawn_detached(io_ctx, server.serve(3));

        ManagerFixture fixture;
        fixture.config.server_url = base + "/mcp";
        fixture.config.client_id = "test-client";
        fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
        fixture.config.policy = loopback_policy(server.origin());

        int callbacks = 0;
        std::string message;
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            auto callback = [&callbacks](const mcp::auth::AuthorizationRequest& request)
                -> mcp::Task<mcp::auth::AuthorizationResponse> {
                ++callbacks;
                mcp::auth::AuthorizationResponse response;
                response.code = "test-authorization-code";
                response.state = request.state;
                response.iss = request.issuer;
                co_return response;
            };
            mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store,
                                                         fixture.config, callback);
            try {
                (void)co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                            R"(/prm")");
            } catch (const std::exception& error) {
                message = error.what();
            }
            server.close();
        });

        io_ctx.run();

        EXPECT_NE(message.find("S256"), std::string::npos) << message;
        // No authorization request was built and the token endpoint was never reached.
        EXPECT_EQ(callbacks, 0);
        EXPECT_EQ(server.targets().size(), 2U);
        EXPECT_TRUE(fixture.store->load(base + "/mcp") == std::nullopt);
    }
}

namespace {

struct ChallengeOutcome {
    bool authorized{false};
    std::string error;
    std::optional<mcp::auth::AuthorizationRequest> record;
};

mcp::Task<ChallengeOutcome> handle(mcp::auth::OAuthAuthorizationManager& manager,
                                   std::string challenge) {
    ChallengeOutcome outcome;
    try {
        outcome.authorized = co_await manager.try_handle_challenge(challenge);
        outcome.record = manager.last_authorization_request();
    } catch (const std::exception& error) {
        outcome.error = error.what();
    }
    co_return outcome;
}

mcp::auth::OAuthAuthorizationConfig legacy_config(const std::string& base) {
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(base);
    return config;
}

bool is_protected_resource_target(const std::string& target) {
    return target.rfind("/.well-known/oauth-protected-resource", 0) == 0;
}

}  // namespace

// A 2025-03-26 server publishes no protected resource metadata; its authorization server is its
// origin, whose metadata may name an issuer under a path of that origin.
TEST(AuthAuthorizationManagerTest, TakesTheOriginForTheAuthorizationServerOfAServerWithoutMetadata) {
    for (const std::string prefix : {"", "/oauth"}) {
        SCOPED_TRACE(prefix);
        asio::io_context io_ctx;
        LoopbackServer server(io_ctx);
        const auto base = server.base_url();
        server.set_handler([&base, &prefix](const http::request<http::string_body>& request) {
            const std::string target(request.target());
            if (target == "/.well-known/oauth-authorization-server") {
                json metadata = auth_server_metadata(base + prefix, false);
                return json_response(metadata);
            }
            if (target == prefix + "/token") {
                return json_response(token_document());
            }
            return status_response(http::status::not_found);
        });
        mcp_test::spawn_detached(io_ctx, server.serve(4));

        bool consent_saw_fallback = false;
        auto callback = [&consent_saw_fallback](const mcp::auth::AuthorizationRequest& request)
            -> mcp::Task<mcp::auth::AuthorizationResponse> {
            consent_saw_fallback = request.legacy_discovery;
            mcp::auth::AuthorizationResponse response;
            response.code = "test-authorization-code";
            response.state = request.state;
            co_return response;
        };
        ChallengeOutcome outcome;
        auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store,
                                                         legacy_config(base), callback);
            outcome = co_await handle(manager, R"(Bearer realm="mcp")");
            server.close();
        });
        io_ctx.run();

        ASSERT_EQ(outcome.error, "");
        EXPECT_TRUE(outcome.authorized);
        EXPECT_TRUE(consent_saw_fallback);
        ASSERT_TRUE(outcome.record.has_value());
        EXPECT_TRUE(outcome.record->legacy_discovery);
        EXPECT_EQ(outcome.record->issuer, base + prefix);
        EXPECT_EQ(outcome.record->resource, base + "/mcp");
        EXPECT_EQ(outcome.record->authorization_url.rfind(base + prefix + "/authorize?", 0), 0U);
        const std::vector<std::string> expected{
            "/.well-known/oauth-protected-resource/mcp", "/.well-known/oauth-protected-resource",
            "/.well-known/oauth-authorization-server", prefix + "/token"};
        EXPECT_EQ(server.targets(), expected);
        ASSERT_TRUE(store->load(base + "/mcp").has_value());
        EXPECT_EQ(store->load(base + "/mcp")->access_token, "granted-access-token");
    }
}

TEST(AuthAuthorizationManagerTest, UsesTheDefaultEndpointsWhenTheOriginPublishesNoMetadataEither) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler([](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/register") {
            auto response = json_response({{"client_id", "registered-client"}});
            response.result(http::status::created);
            return response;
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(6));

    auto config = legacy_config(base);
    // No client_id, so the client registers at the default registration endpoint.
    config.client_id.clear();
    config.deprecation_handler = [](const mcp::DeprecationNotice&) {};
    ChallengeOutcome outcome;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(),
                                                     std::make_shared<mcp::auth::InMemoryTokenStore>(),
                                                     config, echoing_callback(nullptr));
        outcome = co_await handle(manager, R"(Bearer realm="mcp")");
        server.close();
    });
    io_ctx.run();

    ASSERT_EQ(outcome.error, "");
    EXPECT_TRUE(outcome.authorized);
    ASSERT_TRUE(outcome.record.has_value());
    EXPECT_TRUE(outcome.record->legacy_discovery);
    EXPECT_EQ(outcome.record->issuer, base);
    EXPECT_EQ(outcome.record->client_id, "registered-client");
    const auto& url = outcome.record->authorization_url;
    EXPECT_EQ(url.rfind(base + "/authorize?", 0), 0U) << url;
    EXPECT_NE(url.find("code_challenge_method=S256"), std::string::npos) << url;
    EXPECT_NE(url.find("code_challenge="), std::string::npos) << url;
    const std::vector<std::string> expected{"/.well-known/oauth-protected-resource/mcp",
                                            "/.well-known/oauth-protected-resource",
                                            "/.well-known/oauth-authorization-server",
                                            "/.well-known/openid-configuration",
                                            "/register",
                                            "/token"};
    EXPECT_EQ(server.targets(), expected);
}

// Revision 2025-03-26 names only the RFC 8414 location, so what the OpenID Connect location answers
// does not decide whether the origin publishes metadata.
TEST(AuthAuthorizationManagerTest, UsesTheDefaultEndpointsWhateverTheOpenIdLocationAnswers) {
    for (const auto status : {http::status::unauthorized, http::status::method_not_allowed,
                              http::status::internal_server_error}) {
        SCOPED_TRACE(static_cast<int>(status));
        asio::io_context io_ctx;
        LoopbackServer server(io_ctx);
        const auto base = server.base_url();
        server.set_handler([status](const http::request<http::string_body>& request) {
            const std::string target(request.target());
            if (target == "/.well-known/openid-configuration") {
                return status_response(status);
            }
            if (target == "/register") {
                auto response = json_response({{"client_id", "registered-client"}});
                response.result(http::status::created);
                return response;
            }
            if (target == "/token") {
                return json_response(token_document());
            }
            return status_response(http::status::not_found);
        });
        mcp_test::spawn_detached(io_ctx, server.serve(6));

        auto config = legacy_config(base);
        config.client_id.clear();
        config.deprecation_handler = [](const mcp::DeprecationNotice&) {};
        ChallengeOutcome outcome;
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            mcp::auth::OAuthAuthorizationManager manager(
                io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
                echoing_callback(nullptr));
            outcome = co_await handle(manager, R"(Bearer realm="mcp")");
            server.close();
        });
        io_ctx.run();

        ASSERT_EQ(outcome.error, "");
        EXPECT_TRUE(outcome.authorized);
        ASSERT_TRUE(outcome.record.has_value());
        EXPECT_EQ(outcome.record->issuer, base);
        EXPECT_EQ(outcome.record->authorization_url.rfind(base + "/authorize?", 0), 0U);
    }
}

// With the default endpoints no document names an issuer, so injected credentials bind to the
// origin however the application spells it.
TEST(AuthAuthorizationManagerTest, BindsInjectedCredentialsToTheOriginOfTheDefaultEndpoints) {
    for (const std::string spelling : {"canonical", "slash", "upper"}) {
        SCOPED_TRACE(spelling);
        asio::io_context io_ctx;
        LoopbackServer server(io_ctx);
        const auto base = server.base_url();
        server.set_handler([](const http::request<http::string_body>& request) {
            if (std::string(request.target()) == "/token") {
                return json_response(token_document());
            }
            return status_response(http::status::not_found);
        });
        mcp_test::spawn_detached(io_ctx, server.serve(6));

        auto config = legacy_config(base);
        config.client_secret = "injected-secret";
        if (spelling == "canonical") {
            config.client_issuer = base;
        } else if (spelling == "slash") {
            config.client_issuer = base + "/";
        } else {
            config.client_issuer = "HTTP" + base.substr(4);
        }
        ChallengeOutcome outcome;
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            mcp::auth::OAuthAuthorizationManager manager(
                io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
                echoing_callback(nullptr));
            outcome = co_await handle(manager, R"(Bearer realm="mcp")");
            server.close();
        });
        io_ctx.run();

        ASSERT_EQ(outcome.error, "");
        EXPECT_TRUE(outcome.authorized);
        ASSERT_TRUE(outcome.record.has_value());
        EXPECT_EQ(outcome.record->client_id, config.client_id);
    }
}

TEST(AuthAuthorizationManagerTest, DoesNotFallBackWhenTheFallbackIsOffOrTheMissIsNotAnAbsence) {
    struct Case {
        const char* name;
        bool fallback;
        std::string challenge;
        http::status root_status;
        std::size_t requests;
    };
    const std::vector<Case> cases{
        {"fallback off", false, R"(Bearer realm="mcp")", http::status::not_found, 2},
        {"server error", true, R"(Bearer realm="mcp")", http::status::internal_server_error, 2},
        {"challenge url", true, R"(Bearer resource_metadata="{base}/custom/prm.json")",
         http::status::not_found, 1},
    };
    for (const auto& entry : cases) {
        SCOPED_TRACE(entry.name);
        asio::io_context io_ctx;
        LoopbackServer server(io_ctx);
        const auto base = server.base_url();
        server.set_handler([&entry](const http::request<http::string_body>& request) {
            if (std::string(request.target()) == "/.well-known/oauth-protected-resource") {
                return status_response(entry.root_status);
            }
            return status_response(http::status::not_found);
        });
        mcp_test::spawn_detached(io_ctx, server.serve(4));

        auto config = legacy_config(base);
        config.legacy_discovery_fallback = entry.fallback;
        auto challenge = entry.challenge;
        if (const auto at = challenge.find("{base}"); at != std::string::npos) {
            challenge.replace(at, 6, base);
        }
        ChallengeOutcome outcome;
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            mcp::auth::OAuthAuthorizationManager manager(
                io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
                echoing_callback(nullptr));
            outcome = co_await handle(manager, challenge);
            server.close();
        });
        io_ctx.run();

        EXPECT_NE(outcome.error.find("Failed to discover protected resource metadata"),
                  std::string::npos)
            << outcome.error;
        EXPECT_EQ(server.targets().size(), entry.requests);
    }
}

TEST(AuthAuthorizationManagerTest, DoesNotFallBackWhenTheInjectedCredentialsBelongToAnotherOrigin) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler([](const http::request<http::string_body>&) {
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(4));

    auto config = legacy_config(base);
    config.client_secret = "injected-secret";
    config.client_issuer = "https://as.example.com";
    ChallengeOutcome outcome;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(),
                                                     std::make_shared<mcp::auth::InMemoryTokenStore>(),
                                                     config, echoing_callback(nullptr));
        outcome = co_await handle(manager, R"(Bearer realm="mcp")");
        server.close();
    });
    io_ctx.run();

    EXPECT_NE(outcome.error.find("Failed to discover protected resource metadata"), std::string::npos)
        << outcome.error;
    // Only the two protected resource locations: the origin's metadata is never asked for.
    EXPECT_EQ(server.targets().size(), 2U);
}

TEST(AuthAuthorizationManagerTest, RefusesAnOriginsMetadataWhoseIssuerIsOnAnotherOrigin) {
    for (const std::string suffix : {"https://as.example.com", ".attacker.test"}) {
        SCOPED_TRACE(suffix);
        asio::io_context io_ctx;
        LoopbackServer server(io_ctx);
        const auto base = server.base_url();
        const auto issuer = suffix.front() == '.' ? base + suffix : suffix;
        server.set_handler([&base, &issuer](const http::request<http::string_body>& request) {
            if (std::string(request.target()) == "/.well-known/oauth-authorization-server") {
                auto metadata = auth_server_metadata(base, false);
                metadata["issuer"] = issuer;
                return json_response(metadata);
            }
            return status_response(http::status::not_found);
        });
        mcp_test::spawn_detached(io_ctx, server.serve(4));

        ChallengeOutcome outcome;
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            mcp::auth::OAuthAuthorizationManager manager(
                io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(),
                legacy_config(base), echoing_callback(nullptr));
            outcome = co_await handle(manager, R"(Bearer realm="mcp")");
            server.close();
        });
        io_ctx.run();

        EXPECT_NE(outcome.error.find("issuer does not identify the server"), std::string::npos)
            << outcome.error;
        EXPECT_EQ(server.targets().size(), 3U);
    }
}

// The spelling of the scheme and host in server_url does not decide whether the origin's metadata
// names it: the same server answers whichever way the application wrote its URL.
TEST(AuthAuthorizationManagerTest, TakesAnOriginSpelledInUpperCaseForItself) {
    struct Case {
        const char* name;
        std::string issuer_host;
        std::string prefix;
        bool accepted;
    };
    const std::vector<Case> cases{
        {"lower-case issuer", "localhost", "", true},
        {"lower-case issuer under a path", "localhost", "/oauth", true},
        {"upper-case issuer", "LocalHost", "", true},
        {"another host with the origin as its prefix", "localhost.attacker.test", "", false},
        {"another host with the origin as its prefix, under a path", "localhost.attacker.test",
         "/oauth", false},
    };
    for (const auto& entry : cases) {
        SCOPED_TRACE(entry.name);
        asio::io_context io_ctx;
        LoopbackServer server(io_ctx);
        const auto port = std::to_string(server.port());
        const auto canonical = "http://localhost:" + port;
        const auto issuer = "http://" + entry.issuer_host + ":" + port + entry.prefix;
        server.set_handler([&](const http::request<http::string_body>& request) {
            const std::string target(request.target());
            if (target == "/.well-known/oauth-authorization-server") {
                auto metadata = auth_server_metadata(issuer, false);
                return json_response(metadata);
            }
            if (target == entry.prefix + "/token") {
                return json_response(token_document());
            }
            return status_response(http::status::not_found);
        });
        mcp_test::spawn_detached(io_ctx, server.serve(4));

        auto config = legacy_config(canonical);
        config.server_url = "http://LOCALHOST:" + port + "/mcp";
        config.host_resolver = [](const std::string&, const std::string&) {
            return std::vector<std::string>{"127.0.0.1"};
        };
        ChallengeOutcome outcome;
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            mcp::auth::OAuthAuthorizationManager manager(
                io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
                echoing_callback(nullptr));
            outcome = co_await handle(manager, R"(Bearer realm="mcp")");
            server.close();
        });
        io_ctx.run();

        if (entry.accepted) {
            ASSERT_EQ(outcome.error, "");
            EXPECT_TRUE(outcome.authorized);
            ASSERT_TRUE(outcome.record.has_value());
            EXPECT_EQ(outcome.record->issuer, issuer);
        } else {
            EXPECT_NE(outcome.error.find("issuer does not identify the server"), std::string::npos)
                << outcome.error;
        }
    }
}

TEST(AuthAuthorizationManagerTest, NamesTheProtocolRevisionWhenReadingAnOriginsMetadata) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, false));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(4));

    ChallengeOutcome outcome;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(),
                                                     std::make_shared<mcp::auth::InMemoryTokenStore>(),
                                                     legacy_config(base), echoing_callback(nullptr));
        outcome = co_await handle(manager, R"(Bearer realm="mcp")");
        server.close();
    });
    io_ctx.run();

    ASSERT_EQ(outcome.error, "");
    const std::vector<std::string> expected_targets{
        "/.well-known/oauth-protected-resource/mcp", "/.well-known/oauth-protected-resource",
        "/.well-known/oauth-authorization-server", "/token"};
    ASSERT_EQ(server.targets(), expected_targets);
    const std::vector<std::string> expected_versions{"", "", "2025-03-26", ""};
    EXPECT_EQ(server.protocol_versions(), expected_versions);
}

// A guard that refuses the fallback says so, so that the two 404s are not all the application reads.
TEST(AuthAuthorizationManagerTest, SaysWhenAGuardRefusedTheFallback) {
    struct Case {
        const char* name;
        bool credentials_of_another_origin;
        bool fallback;
        const char* clause;
    };
    const std::vector<Case> cases{
        {"fallback off", false, false, "legacy_discovery_fallback is false"},
        {"credentials of another origin", true, true, "issuer on another origin"},
    };
    for (const auto& entry : cases) {
        SCOPED_TRACE(entry.name);
        asio::io_context io_ctx;
        LoopbackServer server(io_ctx);
        const auto base = server.base_url();
        server.set_handler([](const http::request<http::string_body>&) {
            return status_response(http::status::not_found);
        });
        mcp_test::spawn_detached(io_ctx, server.serve(4));

        auto config = legacy_config(base);
        config.legacy_discovery_fallback = entry.fallback;
        if (entry.credentials_of_another_origin) {
            config.client_secret = "injected-secret";
            config.client_issuer = "https://as.example.com";
        }
        ChallengeOutcome outcome;
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            mcp::auth::OAuthAuthorizationManager manager(
                io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
                echoing_callback(nullptr));
            outcome = co_await handle(manager, R"(Bearer realm="mcp")");
            server.close();
        });
        io_ctx.run();

        EXPECT_NE(outcome.error.find("Failed to discover protected resource metadata"),
                  std::string::npos)
            << outcome.error;
        EXPECT_NE(outcome.error.find("2025-03-26 discovery fallback was not tried"), std::string::npos)
            << outcome.error;
        EXPECT_NE(outcome.error.find(entry.clause), std::string::npos) << outcome.error;
    }
}

// Once this manager has accepted a protected resource metadata document, a later 404 for it is a
// server fault, not a sign of a 2025-03-26 server. A new manager has no such record.
TEST(AuthAuthorizationManagerTest, StopsFallingBackOnceItAcceptedResourceMetadata) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    bool publish = true;
    server.set_handler([&base, &publish](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (publish && target == "/.well-known/oauth-protected-resource/mcp") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, false));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(10));

    const auto config = legacy_config(base);
    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    ChallengeOutcome first;
    ChallengeOutcome second;
    ChallengeOutcome fresh;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        {
            mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                         echoing_callback(nullptr));
            first = co_await handle(manager, R"(Bearer realm="mcp")");
            publish = false;
            second = co_await handle(manager, R"(Bearer realm="mcp")");
        }
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        fresh = co_await handle(manager, R"(Bearer realm="mcp")");
        server.close();
    });
    io_ctx.run();

    ASSERT_EQ(first.error, "");
    EXPECT_TRUE(first.authorized);
    ASSERT_TRUE(first.record.has_value());
    EXPECT_FALSE(first.record->legacy_discovery);
    EXPECT_NE(second.error.find("Failed to discover protected resource metadata"), std::string::npos)
        << second.error;
    ASSERT_EQ(fresh.error, "");
    EXPECT_TRUE(fresh.authorized);
    ASSERT_TRUE(fresh.record.has_value());
    EXPECT_TRUE(fresh.record->legacy_discovery);
}

// Nothing the fallback stands in for is cached: the next challenge reads the protected resource
// metadata again and uses it once the server publishes it.
TEST(AuthAuthorizationManagerTest, ReadsTheResourceMetadataAgainAfterAFallback) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    bool publish = false;
    server.set_handler([&base, &publish](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (publish && target == "/.well-known/oauth-protected-resource/mcp") {
            return json_response({{"resource", base + "/mcp"},
                                  {"authorization_servers", json::array({base})},
                                  {"scopes_supported", json::array({"mcp:read"})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, false));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(10));

    ChallengeOutcome first;
    ChallengeOutcome second;
    std::size_t first_requests = 0;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(),
                                                     std::make_shared<mcp::auth::InMemoryTokenStore>(),
                                                     legacy_config(base), echoing_callback(nullptr));
        first = co_await handle(manager, R"(Bearer realm="mcp")");
        first_requests = server.targets().size();
        publish = true;
        second = co_await handle(manager, R"(Bearer realm="mcp")");
        server.close();
    });
    io_ctx.run();

    ASSERT_EQ(first.error, "");
    ASSERT_TRUE(first.record.has_value());
    EXPECT_TRUE(first.record->legacy_discovery);
    EXPECT_FALSE(first.record->scope.has_value());
    ASSERT_EQ(second.error, "");
    EXPECT_TRUE(second.authorized);
    ASSERT_TRUE(second.record.has_value());
    EXPECT_FALSE(second.record->legacy_discovery);
    EXPECT_EQ(second.record->scope, "mcp:read");
    ASSERT_GT(server.targets().size(), first_requests);
    EXPECT_EQ(server.targets()[first_requests], "/.well-known/oauth-protected-resource/mcp");
    EXPECT_TRUE(std::none_of(server.targets().begin() + static_cast<std::ptrdiff_t>(first_requests) + 1,
                             server.targets().end(), is_protected_resource_target));
}

TEST(AuthAuthorizationManagerTest, RefreshesTheStoredTokenAfterAuthorization) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    int token_requests = 0;
    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            ++token_requests;
            if (token_requests == 1) {
                return json_response(token_document());
            }
            return json_response({{"access_token", "renewed-access-token"},
                                  {"token_type", "Bearer"},
                                  {"expires_in", 3600}});
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(4));

    ManagerFixture fixture;
    fixture.config.server_url = base + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server.origin());

    bool refreshed = false;
    std::string token_after_refresh;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store,
                                                     fixture.config, echoing_callback(nullptr));
        (void)co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                    R"(/prm")");
        refreshed = co_await manager.try_refresh_token();
        token_after_refresh = manager.get_access_token();
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(refreshed);
    EXPECT_EQ(token_after_refresh, "renewed-access-token");
    EXPECT_EQ(token_requests, 2);
    // The refresh grant reuses the refresh token issued with the original grant.
    EXPECT_NE(server.bodies()[3].find("grant_type=refresh_token"), std::string::npos);
    EXPECT_NE(server.bodies()[3].find("refresh_token=granted-refresh-token"), std::string::npos);
}

TEST(AuthDiscoveryChallengeUrlTest, ChallengeSuppliedUrlSuppressesTheWellKnownFallback) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/custom/location.json") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        // Any well-known probe would be a priority-order violation, so report it as such.
        return json_response({{"resource", "well-known-should-not-be-probed"},
                              {"authorization_servers", json::array({base})}});
    });
    mcp_test::spawn_detached(io_ctx, server.serve(2));

    std::string resource;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
        client->set_metadata_policy(loopback_policy(server.origin()));
        mcp::auth::OAuthDiscoveryClient discovery(client);
        const auto metadata = co_await discovery.discover_protected_resource(
            base + "/mcp", std::optional<std::string>(base + "/custom/location.json"));
        resource = metadata.resource;
        server.close();
    });

    io_ctx.run();

    EXPECT_EQ(resource, base + "/mcp");
    ASSERT_EQ(server.targets().size(), 1U);
    EXPECT_EQ(server.targets()[0], "/custom/location.json");
}

namespace {

/// An Authenticator that overrides only the two original pure virtuals and not the challenge hook;
/// it must keep working unchanged.
class LegacyAuthenticator final : public mcp::auth::Authenticator {
   public:
    [[nodiscard]] std::string get_access_token() const override { return access_token_; }

    mcp::Task<bool> try_refresh_token() override {
        ++refreshes_;
        access_token_ = "legacy-refreshed-token";
        co_return true;
    }

    [[nodiscard]] int refreshes() const { return refreshes_; }

   private:
    std::string access_token_;
    int refreshes_{0};
};

}  // namespace

TEST(AuthChallengeReplayTest, LegacyAuthenticatorsStillFallThroughToRefresh) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler([](const http::request<http::string_body>& request) {
        if (request[http::field::authorization].empty()) {
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer realm="mcp", resource_metadata="https://blocked.test/prm")");
            return challenge;
        }
        return status_response(http::status::accepted);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(2));

    auto authenticator = std::make_shared<LegacyAuthenticator>();
    const std::string wire = R"({"jsonrpc":"2.0","id":7,"method":"ping"})";
    std::exception_ptr failure;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(),
                                                                server.base_url() + "/mcp");
        mcp::auth::OAuthClientTransport transport(inner, authenticator);
        try {
            co_await transport.write_message(wire);
        } catch (...) {
            failure = std::current_exception();
        }
        transport.close();
        server.close();
    });

    io_ctx.run();

    ASSERT_EQ(failure, nullptr);
    // The default challenge hook reported that it handled nothing, so the legacy refresh ran.
    EXPECT_EQ(authenticator->refreshes(), 1);
    ASSERT_EQ(server.bodies().size(), 2U);
    EXPECT_EQ(server.bodies()[1], wire);
    EXPECT_EQ(server.authorizations()[1], "Bearer legacy-refreshed-token");
}

namespace {

/// Drive one challenge against a manager whose resolver is instrumented, and report the refusal.
struct RefusalOutcome {
    bool threw{false};
    mcp::auth::MetadataUrlDecision decision{mcp::auth::MetadataUrlDecision::eAllowed};
    int resolver_calls{0};
};

RefusalOutcome refuse_challenge(const std::string& challenge,
                                const std::vector<std::string>& extra_origins) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler(
        [](const http::request<http::string_body>&) { return status_response(http::status::ok); });
    mcp_test::spawn_detached(io_ctx, server.serve(1));

    RefusalOutcome outcome;
    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = server.base_url() + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());
    for (const auto& origin : extra_origins) {
        config.policy.allowed_origins.push_back(origin);
    }
    config.host_resolver = [&outcome](const std::string&,
                                      const std::string&) -> std::vector<std::string> {
        ++outcome.resolver_calls;
        return {"127.0.0.1"};
    };

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        try {
            (void)co_await manager.try_handle_challenge(challenge);
        } catch (const mcp::auth::MetadataPolicyError& error) {
            outcome.threw = true;
            outcome.decision = error.decision();
        } catch (...) {
            // Reported as a non-refusal by leaving `threw` false.
        }
        server.close();
    });

    io_ctx.run();
    return outcome;
}

}  // namespace

// The link-local metadata service is the canonical SSRF target. It must be refused before the host
// is ever resolved, and resolution is the only route to a socket.
TEST(AuthMetadataSsrfTest, RefusesTheLinkLocalMetadataServiceWithoutResolving) {
    const auto outcome =
        refuse_challenge(R"(Bearer resource_metadata="http://169.254.169.254/latest/meta-data")",
                         {"http://169.254.169.254"});
    EXPECT_TRUE(outcome.threw);
    EXPECT_EQ(outcome.decision, mcp::auth::MetadataUrlDecision::eSchemeNotAllowed);
    EXPECT_EQ(outcome.resolver_calls, 0);
}

TEST(AuthMetadataSsrfTest, RefusesAPrivateRangeTargetWithoutResolving) {
    const auto outcome = refuse_challenge(R"(Bearer resource_metadata="http://10.10.10.10/prm")",
                                          {"http://10.10.10.10"});
    EXPECT_TRUE(outcome.threw);
    EXPECT_EQ(outcome.decision, mcp::auth::MetadataUrlDecision::eSchemeNotAllowed);
    EXPECT_EQ(outcome.resolver_calls, 0);
}

TEST(AuthMetadataSsrfTest, RefusesPlainHttpToANonLoopbackHostWithoutResolving) {
    const auto outcome =
        refuse_challenge(R"(Bearer resource_metadata="http://metadata.example.test/prm")",
                         {"http://metadata.example.test"});
    EXPECT_TRUE(outcome.threw);
    EXPECT_EQ(outcome.decision, mcp::auth::MetadataUrlDecision::eSchemeNotAllowed);
    EXPECT_EQ(outcome.resolver_calls, 0);
}

TEST(AuthMetadataSsrfTest, RefusesAnUnlistedOriginWithoutResolving) {
    const auto outcome =
        refuse_challenge(R"(Bearer resource_metadata="https://unlisted.example.test/prm")", {});
    EXPECT_TRUE(outcome.threw);
    EXPECT_EQ(outcome.decision, mcp::auth::MetadataUrlDecision::eOriginNotAllowed);
    EXPECT_EQ(outcome.resolver_calls, 0);
}

// Address-level refusal. The server below is live and would accept instantly, and one of the two
// resolved answers points straight at it, so a non-zero accept count means a socket was opened
// despite the other answer being blocked.
TEST(AuthMetadataSsrfTest, RefusesTheWholeAnswerWhenOneResolvedAddressIsBlocked) {
    asio::io_context io_ctx;
    LoopbackServer canary(io_ctx);

    canary.set_handler([](const http::request<http::string_body>&) {
        return json_response({{"resource", "http://unused"}});
    });
    mcp_test::spawn_detached(io_ctx, canary.serve(1));

    int resolver_calls = 0;
    bool refused = false;
    auto decision = mcp::auth::MetadataUrlDecision::eAllowed;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthHttpClient client(io_ctx.get_executor());
        auto policy = loopback_policy("http://localhost:" + std::to_string(canary.port()));
        client.set_metadata_policy(policy);
        client.set_host_resolver(
            [&](const std::string&, const std::string&) -> std::vector<std::string> {
                ++resolver_calls;
                return {"127.0.0.1", "169.254.169.254"};
            });
        try {
            (void)co_await client.get_json("http://localhost:" + std::to_string(canary.port()) +
                                           "/prm");
        } catch (const mcp::auth::MetadataPolicyError& error) {
            refused = true;
            decision = error.decision();
        }
        canary.close();
    });

    io_ctx.run();

    EXPECT_TRUE(refused);
    EXPECT_EQ(decision, mcp::auth::MetadataUrlDecision::eAddressLinkLocal);
    EXPECT_EQ(resolver_calls, 1);
    EXPECT_EQ(canary.accepts(), 0);
}

// Resolve-then-pin: the addresses of one lookup are used for the connection and no second lookup
// happens, so a name that rebinds after the first answer cannot redirect the fetch.
TEST(AuthMetadataSsrfTest, PinsTheFirstResolutionSoRebindingCannotRedirectTheFetch) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler([](const http::request<http::string_body>&) {
        return json_response(
            {{"resource", "http://pinned"}, {"authorization_servers", json::array({"http://pinned"})}});
    });
    mcp_test::spawn_detached(io_ctx, server.serve(1));

    int resolver_calls = 0;
    std::string resolved_resource;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthHttpClient client(io_ctx.get_executor());
        client.set_metadata_policy(
            loopback_policy("http://localhost:" + std::to_string(server.port())));
        client.set_host_resolver(
            [&](const std::string&, const std::string&) -> std::vector<std::string> {
                ++resolver_calls;
                // A rebinding resolver: benign first, hostile on any later lookup.
                if (resolver_calls == 1) {
                    return {"127.0.0.1"};
                }
                return {"169.254.169.254"};
            });
        const auto document =
            co_await client.get_json("http://localhost:" + std::to_string(server.port()) + "/prm");
        resolved_resource = document.at("resource").get<std::string>();
        server.close();
    });

    io_ctx.run();

    EXPECT_EQ(resolved_resource, "http://pinned");
    EXPECT_EQ(resolver_calls, 1);
    EXPECT_EQ(server.accepts(), 1);
}

TEST(AuthMetadataRedirectTest, RefusesARedirectOntoABlockedTarget) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler([](const http::request<http::string_body>&) {
        http::response<http::string_body> response{http::status::found, 11};
        response.set(http::field::location, "http://169.254.169.254/latest/meta-data");
        return response;
    });
    mcp_test::spawn_detached(io_ctx, server.serve(2));

    bool refused = false;
    auto decision = mcp::auth::MetadataUrlDecision::eAllowed;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthHttpClient client(io_ctx.get_executor());
        auto policy = loopback_policy(server.origin());
        policy.allowed_origins.emplace_back("http://169.254.169.254");
        client.set_metadata_policy(policy);
        try {
            (void)co_await client.get_json(server.base_url() + "/prm");
        } catch (const mcp::auth::MetadataPolicyError& error) {
            refused = true;
            decision = error.decision();
        }
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(refused);
    EXPECT_EQ(decision, mcp::auth::MetadataUrlDecision::eSchemeNotAllowed);
    // Only the original hop was made; the redirect target was refused rather than followed.
    EXPECT_EQ(server.accepts(), 1);
}

TEST(AuthMetadataRedirectTest, BoundsTheRedirectChain) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler([](const http::request<http::string_body>&) {
        http::response<http::string_body> response{http::status::found, 11};
        response.set(http::field::location, "/again");
        return response;
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    bool refused = false;
    auto decision = mcp::auth::MetadataUrlDecision::eAllowed;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthHttpClient client(io_ctx.get_executor());
        auto policy = loopback_policy(server.origin());
        policy.max_redirects = 2;
        client.set_metadata_policy(policy);
        try {
            (void)co_await client.get_json(server.base_url() + "/prm");
        } catch (const mcp::auth::MetadataPolicyError& error) {
            refused = true;
            decision = error.decision();
        }
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(refused);
    EXPECT_EQ(decision, mcp::auth::MetadataUrlDecision::eRedirectLimitExceeded);
    // The initial request plus exactly two redirects.
    EXPECT_EQ(server.accepts(), 3);
}

// A relative Location stays relative even when its query carries a URL: only a scheme at its start
// makes a reference absolute (RFC 3986 section 4.3).
TEST(AuthMetadataRedirectTest, FollowsARelativeRedirectWhoseQueryNamesAUrl) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler([](const http::request<http::string_body>& request) {
        if (request.target() == "/prm") {
            http::response<http::string_body> response{http::status::found, 11};
            response.set(http::field::location, "/moved?from=http://example.com/");
            return response;
        }
        return json_response({{"ok", true}});
    });
    mcp_test::spawn_detached(io_ctx, server.serve(2));

    std::string failure;
    json body;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthHttpClient client(io_ctx.get_executor());
        client.set_metadata_policy(loopback_policy(server.origin()));
        try {
            body = co_await client.get_json(server.base_url() + "/prm");
        } catch (const std::exception& error) {
            failure = error.what();
        }
        server.close();
    });

    io_ctx.run();

    EXPECT_EQ(failure, "");
    EXPECT_EQ(body, json({{"ok", true}}));
    ASSERT_EQ(server.targets().size(), 2U);
    EXPECT_EQ(server.targets()[1], "/moved?from=http://example.com/");
}

// A Location that is a relative path resolves against the directory of the URL that answered,
// without that URL's query, and against the root when the URL has no path (RFC 3986 section 5.2).
TEST(AuthMetadataRedirectTest, FollowsPathRelativeRedirectsFromTheAnsweringDirectory) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler([](const http::request<http::string_body>& request) {
        const auto redirect = [](const char* location) {
            http::response<http::string_body> response{http::status::found, 11};
            response.set(http::field::location, location);
            return response;
        };
        if (request.target() == "/meta/prm?tenant=1") {
            return redirect("moved.json");
        }
        if (request.target() == "/meta/moved.json") {
            return redirect("final.json?v=2");
        }
        if (request.target() == "/") {
            return redirect("start.json");
        }
        return json_response({{"ok", true}});
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    std::string failure;
    json nested;
    json rooted;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthHttpClient client(io_ctx.get_executor());
        client.set_metadata_policy(loopback_policy(server.origin()));
        try {
            nested = co_await client.get_json(server.base_url() + "/meta/prm?tenant=1");
            rooted = co_await client.get_json(server.base_url());
        } catch (const std::exception& error) {
            failure = error.what();
        }
        server.close();
    });

    io_ctx.run();

    EXPECT_EQ(failure, "");
    EXPECT_EQ(nested, json({{"ok", true}}));
    EXPECT_EQ(rooted, json({{"ok", true}}));
    EXPECT_EQ(server.targets(), (std::vector<std::string>{"/meta/prm?tenant=1", "/meta/moved.json",
                                                          "/meta/final.json?v=2", "/", "/start.json"}));
}

TEST(AuthMetadataSizeCapTest, RejectsAnOversizedMetadataResponse) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler([](const http::request<http::string_body>&) {
        http::response<http::string_body> response{http::status::ok, 11};
        response.set(http::field::content_type, "application/json");
        response.body() = json{{"padding", std::string(64 * 1024, 'x')}}.dump();
        return response;
    });
    mcp_test::spawn_detached(io_ctx, server.serve(1));

    bool refused = false;
    auto decision = mcp::auth::MetadataUrlDecision::eAllowed;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthHttpClient client(io_ctx.get_executor());
        auto policy = loopback_policy(server.origin());
        policy.max_response_bytes = 4096;
        client.set_metadata_policy(policy);
        try {
            (void)co_await client.get_json(server.base_url() + "/prm");
        } catch (const mcp::auth::MetadataPolicyError& error) {
            refused = true;
            decision = error.decision();
        }
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(refused);
    EXPECT_EQ(decision, mcp::auth::MetadataUrlDecision::eResponseTooLarge);
}

TEST(AuthMetadataSizeCapTest, AcceptsAResponseWithinTheCap) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);

    server.set_handler([](const http::request<http::string_body>&) {
        return json_response({{"resource", "http://small"}});
    });
    mcp_test::spawn_detached(io_ctx, server.serve(1));

    std::string resource;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthHttpClient client(io_ctx.get_executor());
        auto policy = loopback_policy(server.origin());
        policy.max_response_bytes = 4096;
        client.set_metadata_policy(policy);
        const auto document = co_await client.get_json(server.base_url() + "/prm");
        resource = document.at("resource").get<std::string>();
        server.close();
    });

    io_ctx.run();
    EXPECT_EQ(resource, "http://small");
}

// End-to-end: an unauthenticated MCP request draws a challenge, the challenge drives a full
// authorization exchange, and the original request is replayed byte-for-byte with the new token.
TEST(AuthChallengeReplayTest, ReplaysTheExactRequestAfterChallengeDrivenAuthorization) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            if (request[http::field::authorization].empty()) {
                http::response<http::string_body> challenge{http::status::unauthorized, 11};
                challenge.set(http::field::www_authenticate,
                              R"(Bearer realm="mcp", resource_metadata=")" + base + R"(/prm")");
                return challenge;
            }
            return status_response(http::status::accepted);
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    const std::string wire = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
    std::exception_ptr failure;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
            io_ctx.get_executor(), store, config, echoing_callback(nullptr));
        mcp::auth::OAuthClientTransport transport(inner, manager);
        try {
            co_await transport.write_message(wire);
        } catch (...) {
            failure = std::current_exception();
        }
        transport.close();
        server.close();
    });

    io_ctx.run();

    ASSERT_EQ(failure, nullptr);
    ASSERT_EQ(server.targets().size(), 5U);
    EXPECT_EQ(server.targets()[0], "/mcp");
    EXPECT_EQ(server.targets()[1], "/prm");
    EXPECT_EQ(server.targets()[2], "/.well-known/oauth-authorization-server");
    EXPECT_EQ(server.targets()[3], "/token");
    EXPECT_EQ(server.targets()[4], "/mcp");

    // The replay is the same request, not a reconstruction, and it now carries the acquired token.
    EXPECT_EQ(server.bodies()[4], server.bodies()[0]);
    EXPECT_EQ(server.bodies()[4], wire);
    EXPECT_TRUE(server.authorizations()[0].empty());
    EXPECT_EQ(server.authorizations()[4], "Bearer granted-access-token");
}

// A 401 that carries a challenge, sent once a grant exists, renews that grant with the refresh
// token instead of asking the user to authorize again.
TEST(AuthChallengeReplayTest, RenewsTheGrantBeforeAuthorizingAgainOnAnUnauthorizedChallenge) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            // The access token from the first grant has expired; only the renewed one is accepted.
            if (request[http::field::authorization] == "Bearer renewed-access-token") {
                return status_response(http::status::accepted);
            }
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer error="invalid_token", resource_metadata=")" + base + R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            if (request.body().find("grant_type=refresh_token") != std::string::npos) {
                return json_response({{"access_token", "renewed-access-token"},
                                      {"token_type", "Bearer"},
                                      {"expires_in", 3600}});
            }
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    // Room for repeated authorizations too, so authorizing instead of renewing fails fast below.
    mcp_test::spawn_detached(io_ctx, server.serve(16));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    int callbacks = 0;
    auto callback = [&callbacks](const mcp::auth::AuthorizationRequest& request)
        -> mcp::Task<mcp::auth::AuthorizationResponse> {
        ++callbacks;
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };
    const std::string wire = R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
    std::string failure;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(io_ctx.get_executor(),
                                                                              store, config, callback);
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        mcp::auth::OAuthClientTransport transport(inner, manager);
        try {
            // The first grant, which leaves an access token and a refresh token in the store.
            (void)co_await manager->try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                         R"(/prm")");
            co_await transport.write_message(wire);
        } catch (const std::exception& error) {
            failure = error.what();
        }
        transport.close();
        server.close();
    });

    io_ctx.run();

    ASSERT_EQ(failure, "");
    EXPECT_EQ(callbacks, 1);
    ASSERT_EQ(server.targets().size(), 6U);
    EXPECT_EQ(server.targets()[3], "/mcp");
    EXPECT_EQ(server.authorizations()[3], "Bearer granted-access-token");
    EXPECT_EQ(server.targets()[4], "/token");
    EXPECT_NE(server.bodies()[4].find("grant_type=refresh_token"), std::string::npos);
    EXPECT_NE(server.bodies()[4].find("refresh_token=granted-refresh-token"), std::string::npos);
    EXPECT_EQ(server.targets()[5], "/mcp");
    EXPECT_EQ(server.bodies()[5], wire);
    EXPECT_EQ(server.authorizations()[5], "Bearer renewed-access-token");
}

// A renewed token can be refused too, for instance when the server revoked the grant. The request
// then has to fall back to a new authorization instead of spending its attempts on more refreshes.
TEST(AuthChallengeReplayTest, AuthorizesAgainWhenTheRenewedTokenIsAlsoRefused) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    int code_grants = 0;
    int refresh_grants = 0;
    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            if (request[http::field::authorization] == "Bearer second-grant-token") {
                return status_response(http::status::accepted);
            }
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer error="invalid_token", resource_metadata=")" + base + R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            if (request.body().find("grant_type=refresh_token") != std::string::npos) {
                ++refresh_grants;
                return json_response({{"access_token", "renewed-access-token"},
                                      {"token_type", "Bearer"},
                                      {"expires_in", 3600}});
            }
            ++code_grants;
            auto document = token_document();
            if (code_grants == 2) {
                document["access_token"] = "second-grant-token";
            }
            return json_response(document);
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(24));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    int callbacks = 0;
    auto callback = [&callbacks](const mcp::auth::AuthorizationRequest& request)
        -> mcp::Task<mcp::auth::AuthorizationResponse> {
        ++callbacks;
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };
    const std::string wire = R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
    std::string failure;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(io_ctx.get_executor(),
                                                                              store, config, callback);
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        mcp::auth::OAuthClientTransport transport(inner, manager);
        try {
            (void)co_await manager->try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                         R"(/prm")");
            co_await transport.write_message(wire);
        } catch (const std::exception& error) {
            failure = error.what();
        }
        transport.close();
        server.close();
    });

    io_ctx.run();

    ASSERT_EQ(failure, "");
    EXPECT_EQ(refresh_grants, 1);
    EXPECT_EQ(code_grants, 2);
    EXPECT_EQ(callbacks, 2);
    ASSERT_FALSE(server.authorizations().empty());
    EXPECT_EQ(server.authorizations().back(), "Bearer second-grant-token");
}

// A resource server that refuses every token, even one from a fresh authorization, gets one renewal
// and one new authorization per request. Asking the user a second time would not change its answer.
TEST(AuthChallengeReplayTest, AuthorizesOnceWhenTheServerRefusesEveryToken) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    int code_grants = 0;
    int refresh_grants = 0;
    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer error="invalid_token", resource_metadata=")" + base + R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            if (request.body().find("grant_type=refresh_token") != std::string::npos) {
                ++refresh_grants;
                return json_response({{"access_token", "renewed-access-token"},
                                      {"token_type", "Bearer"},
                                      {"expires_in", 3600}});
            }
            ++code_grants;
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(24));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    int callbacks = 0;
    auto callback = [&callbacks](const mcp::auth::AuthorizationRequest& request)
        -> mcp::Task<mcp::auth::AuthorizationResponse> {
        ++callbacks;
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };
    int callbacks_before_request = 0;
    bool failed = false;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(io_ctx.get_executor(),
                                                                              store, config, callback);
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        mcp::auth::OAuthClientTransport transport(inner, manager);
        try {
            (void)co_await manager->try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                         R"(/prm")");
            callbacks_before_request = callbacks;
            co_await transport.write_message(
                R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        } catch (const std::exception&) {
            failed = true;
        }
        transport.close();
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(failed);
    EXPECT_EQ(callbacks_before_request, 1);
    EXPECT_EQ(refresh_grants, 1);
    EXPECT_EQ(callbacks - callbacks_before_request, 1);
    EXPECT_EQ(code_grants, 2);
}

// Only a 403 whose challenge asks for more scope is a step-up. Any other 403 is an authorization
// decision that a new grant cannot change, so it reaches the caller without a new consent prompt.
TEST(AuthChallengeReplayTest, AForbiddenChallengeWithoutInsufficientScopeIsNotAStepUp) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            http::response<http::string_body> refusal{http::status::forbidden, 11};
            refusal.set(http::field::www_authenticate,
                        R"(Bearer error="invalid_token", resource_metadata=")" + base + R"(/prm")");
            return refusal;
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(16));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    int callbacks = 0;
    auto callback = [&callbacks](const mcp::auth::AuthorizationRequest& request)
        -> mcp::Task<mcp::auth::AuthorizationResponse> {
        ++callbacks;
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };
    const std::string wire = R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
    std::optional<unsigned int> refused_status;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(io_ctx.get_executor(),
                                                                              store, config, callback);
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        mcp::auth::OAuthClientTransport transport(inner, manager);
        try {
            (void)co_await manager->try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                         R"(/prm")");
            co_await transport.write_message(wire);
        } catch (const mcp::HttpStatusError& error) {
            refused_status = error.status();
        } catch (const std::exception&) {
        }
        transport.close();
        server.close();
    });

    io_ctx.run();

    ASSERT_TRUE(refused_status.has_value());
    EXPECT_EQ(*refused_status, 403U);
    EXPECT_EQ(callbacks, 1);
}

namespace {

/// Consent callback that records the scope of every authorization request it is asked to run.
mcp::auth::AuthorizationCallback recording_callback(std::vector<std::string>* scopes) {
    return [scopes](const mcp::auth::AuthorizationRequest& request)
               -> mcp::Task<mcp::auth::AuthorizationResponse> {
        scopes->push_back(request.scope.value_or(""));
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };
}

/// True when every space-separated scope in `needle` appears in `haystack`.
bool has_scopes(const std::string& haystack, const std::vector<std::string>& needle) {
    std::vector<std::string> present;
    std::string current;
    for (const char character : haystack) {
        if (character == ' ') {
            if (!current.empty()) {
                present.push_back(current);
            }
            current.clear();
            continue;
        }
        current.push_back(character);
    }
    if (!current.empty()) {
        present.push_back(current);
    }
    for (const auto& wanted : needle) {
        if (std::find(present.begin(), present.end(), wanted) == present.end()) {
            return false;
        }
    }
    return true;
}

/// Accepts one connection and holds it open without ever reading or writing on it, modelling a
/// discovery or token endpoint that stalls -- the target `close()` must be able to abort without
/// waiting for it to time out on its own.
class StallingServer final {
   public:
    explicit StallingServer(asio::io_context& io_ctx)
        : acceptor_(io_ctx, {asio::ip::make_address("127.0.0.1"), 0}) {}

    [[nodiscard]] unsigned short port() const { return acceptor_.local_endpoint().port(); }
    [[nodiscard]] std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port()); }

    /// Start accepting; the accepted socket is held as a member so the connection stays open (no
    /// FIN, no RST) until this server is destroyed.
    void accept_and_stall() {
        acceptor_.async_accept([this](boost::system::error_code error, asio::ip::tcp::socket socket) {
            if (!error) {
                held_socket_ = std::move(socket);
                accepted_.fetch_add(1);
            }
        });
    }

    /// Safe to poll from a thread other than the one running the io_context.
    [[nodiscard]] int accepted() const { return accepted_.load(); }

    /// Stop accepting, so a pending accept_and_stall() no longer keeps the io_context running.
    void close() {
        boost::system::error_code ignored;
        (void)acceptor_.close(ignored);
    }

   private:
    asio::ip::tcp::acceptor acceptor_;
    std::optional<asio::ip::tcp::socket> held_socket_;
    std::atomic<int> accepted_{0};
};

}  // namespace

TEST(AuthScopeStepUpTest, UnionsTheGrantedScopeWithAForbiddenChallengeAndReplaysTheRequest) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    int mcp_calls = 0;
    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            ++mcp_calls;
            if (mcp_calls == 1) {
                // Unauthenticated: the challenge names a scope that is disjoint from the PRM's
                // `scopes_supported`, and the challenge must still win.
                http::response<http::string_body> challenge{http::status::unauthorized, 11};
                challenge.set(http::field::www_authenticate,
                              R"(Bearer scope="mcp:basic", resource_metadata=")" + base + R"(/prm")");
                return challenge;
            }
            if (mcp_calls == 2) {
                // Step-up: the token is valid, but this operation needs a scope the grant lacks.
                http::response<http::string_body> challenge{http::status::forbidden, 11};
                challenge.set(http::field::www_authenticate,
                              R"(Bearer error="insufficient_scope", scope="mcp:write", )"
                              R"(resource_metadata=")" +
                                  base + R"(/prm")");
                return challenge;
            }
            return status_response(http::status::accepted);
        }
        if (target == "/prm") {
            return json_response({{"resource", base + "/mcp"},
                                  {"authorization_servers", json::array({base})},
                                  {"scopes_supported", json::array({"prm:only"})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(20));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    const std::string wire = R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})";
    std::exception_ptr failure;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
            io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
        mcp::auth::OAuthClientTransport transport(inner, manager);
        try {
            co_await transport.write_message(wire);
        } catch (...) {
            failure = std::current_exception();
        }
        transport.close();
        server.close();
    });

    io_ctx.run();

    ASSERT_EQ(failure, nullptr);
    ASSERT_EQ(requested_scopes.size(), 2U);

    // The challenge scope is authoritative even though it shares nothing with `scopes_supported`:
    // no set relationship between the two may be assumed in either direction.
    EXPECT_EQ(requested_scopes[0], "mcp:basic");
    EXPECT_FALSE(has_scopes(requested_scopes[0], {"prm:only"}));

    // Step-up re-authorizes on the union, so the scope already granted survives the escalation.
    EXPECT_TRUE(has_scopes(requested_scopes[1], {"mcp:basic", "mcp:write"}));
    EXPECT_FALSE(has_scopes(requested_scopes[1], {"prm:only"}));

    // The replay is the same request bytes, carrying the newly acquired token.
    EXPECT_EQ(mcp_calls, 3);
    ASSERT_FALSE(server.bodies().empty());
    EXPECT_EQ(server.bodies().back(), wire);
    EXPECT_EQ(server.authorizations().back(), "Bearer granted-access-token");
}

namespace {

/// The consent prompts one request costs against a server that answers a 401 and then refuses
/// every token with insufficient_scope, with @p options on the transport, and whether it failed.
std::pair<std::size_t, bool> prompts_for_one_request(mcp::auth::OAuthClientTransportOptions options) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    int refusals = 0;

    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            // A scope escalation that will never succeed, exactly as the retry-limit fixture does.
            if (request[http::field::authorization].empty()) {
                http::response<http::string_body> challenge{http::status::unauthorized, 11};
                challenge.set(http::field::www_authenticate,
                              R"(Bearer scope="mcp:admin", resource_metadata=")" + base + R"(/prm")");
                return challenge;
            }
            // A different scope every time, so no refusal asks for what is already granted.
            http::response<http::string_body> challenge{http::status::forbidden, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer error="insufficient_scope", scope="mcp:admin)" +
                              std::to_string(++refusals) + R"(", resource_metadata=")" + base +
                              R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response({{"resource", base + "/mcp"},
                                  {"authorization_servers", json::array({base})},
                                  {"scopes_supported", json::array({"mcp:admin"})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(40));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    std::exception_ptr failure;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
            io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
        mcp::auth::OAuthClientTransport transport(inner, manager, options);
        try {
            co_await transport.write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (...) {
            failure = std::current_exception();
        }
        transport.close();
        server.close();
    });

    io_ctx.run();
    return {requested_scopes.size(), failure != nullptr};
}

}  // namespace

// The refusal is surfaced rather than retried forever: by default a request costs the
// authorization its 401 asks for and one step-up.
TEST(AuthScopeStepUpTest, AllowsOneStepUpPerRequestByDefault) {
    const auto [prompts, failed] = prompts_for_one_request({});
    EXPECT_TRUE(failed);
    EXPECT_EQ(prompts, 2U);
}

// With no step-ups allowed, the 403 goes to the caller; with more, three challenges in all are
// honoured per request.
TEST(AuthScopeStepUpTest, StepUpsPerRequestAreConfigurable) {
    mcp::auth::OAuthClientTransportOptions none;
    none.max_step_ups_per_request = 0;
    const auto [prompts_without, failed_without] = prompts_for_one_request(none);
    EXPECT_TRUE(failed_without);
    EXPECT_EQ(prompts_without, 1U);

    mcp::auth::OAuthClientTransportOptions many;
    many.max_step_ups_per_request = 10;
    const auto [prompts_with, failed_with] = prompts_for_one_request(many);
    EXPECT_TRUE(failed_with);
    EXPECT_EQ(prompts_with, 3U);
}

namespace {

/// What a step-up scenario observed: the scope of every authorization request, and whether the
/// write failed.
struct StepUpOutcome {
    std::vector<std::string> requested_scopes;
    std::exception_ptr failure;
    int mcp_calls{0};
};

/// Writes one request through an OAuthClientTransport against a server that challenges the first
/// call with `first_scope` and then refuses every authorized call with the scope
/// `refusal_scope(n)` returns for the n-th refusal, until it returns an empty string, after which the
/// call succeeds.
StepUpOutcome run_step_up_scenario(
    const std::string& first_scope, const std::function<std::string(int)>& refusal_scope,
    const std::function<void(std::string_view key, bool waiting, std::size_t prompts)>& observer =
        nullptr) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    StepUpOutcome outcome;
    int refusals = 0;
    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            ++outcome.mcp_calls;
            if (request[http::field::authorization].empty()) {
                http::response<http::string_body> challenge{http::status::unauthorized, 11};
                challenge.set(http::field::www_authenticate, R"(Bearer scope=")" + first_scope +
                                                                 R"(", resource_metadata=")" + base +
                                                                 R"(/prm")");
                return challenge;
            }
            const auto scope = refusal_scope(++refusals);
            if (scope.empty()) {
                return status_response(http::status::accepted);
            }
            http::response<http::string_body> challenge{http::status::forbidden, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer error="insufficient_scope", scope=")" + scope +
                              R"(", resource_metadata=")" + base + R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(40));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
            io_ctx.get_executor(), store, config, recording_callback(&outcome.requested_scopes));
        mcp::auth::OAuthClientTransport transport(inner, manager);
        if (observer) {
            // Handed the number of prompts so far, to place the wait around the consent.
            transport.set_interaction_observer([&](std::string_view key, bool waiting) {
                observer(key, waiting, outcome.requested_scopes.size());
            });
        }
        try {
            co_await transport.write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (...) {
            outcome.failure = std::current_exception();
        }
        transport.close();
        server.close();
    });
    io_ctx.run();
    return outcome;
}

}  // namespace

// A refusal that asks only for scopes the token already carries cannot be cured by authorizing
// again, so the user is not prompted and the refusal reaches the caller.
TEST(AuthScopeStepUpTest, ChallengeAddingNoNewScopeDoesNotReauthorize) {
    const auto outcome =
        run_step_up_scenario("mcp:basic mcp:read", [](int) { return std::string("mcp:read"); });

    EXPECT_NE(outcome.failure, nullptr);
    EXPECT_EQ(outcome.requested_scopes.size(), 1U);
    EXPECT_EQ(outcome.mcp_calls, 2);
}

TEST(AuthScopeStepUpTest, ChallengeWithNewScopeStillReauthorizes) {
    const auto outcome = run_step_up_scenario(
        "mcp:basic", [](int n) { return n == 1 ? std::string("mcp:basic mcp:write") : std::string(); });

    EXPECT_EQ(outcome.failure, nullptr);
    ASSERT_EQ(outcome.requested_scopes.size(), 2U);
    EXPECT_TRUE(has_scopes(outcome.requested_scopes[1], {"mcp:basic", "mcp:write"}));
    EXPECT_EQ(outcome.mcp_calls, 3);
}

// A scope one authorization server granted means nothing to another: a step-up that moves to a new
// server asks for the challenge's scope alone, and a challenge back at the first server does not
// inherit what the second one granted.
TEST(AuthScopeStepUpTest, GrantedScopeDoesNotCarryToAnotherIssuer) {
    asio::io_context io_ctx;
    LoopbackServer server_a(io_ctx);
    LoopbackServer server_b(io_ctx);
    const auto base_a = server_a.base_url();
    const auto base_b = server_b.base_url();

    server_a.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base_a + "/mcp"}, {"authorization_servers", json::array({base_a})}});
        }
        if (target == "/prm-b") {
            return json_response(
                {{"resource", base_a + "/mcp"}, {"authorization_servers", json::array({base_b})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base_a, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    server_b.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base_b, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server_a.serve(12));
    mcp_test::spawn_detached(io_ctx, server_b.serve(12));

    ManagerFixture fixture;
    fixture.config.server_url = base_a + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server_a.origin());
    fixture.config.policy.allowed_origins.push_back(server_b.origin());

    std::vector<std::string> requested_scopes;
    std::exception_ptr failure;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store,
                                                     fixture.config,
                                                     recording_callback(&requested_scopes));
        try {
            (void)co_await manager.try_handle_challenge(R"(Bearer scope="a:one", resource_metadata=")" +
                                                        base_a + R"(/prm")");
            (void)co_await manager.try_handle_challenge(
                R"(Bearer error="insufficient_scope", scope="b:two", )"
                R"(resource_metadata=")" +
                base_a + R"(/prm-b")");
            (void)co_await manager.try_handle_challenge(
                R"(Bearer error="insufficient_scope", scope="a:three", )"
                R"(resource_metadata=")" +
                base_a + R"(/prm")");
        } catch (...) {
            failure = std::current_exception();
        }
        server_a.close();
        server_b.close();
    });
    io_ctx.run();

    ASSERT_EQ(failure, nullptr);
    ASSERT_EQ(requested_scopes.size(), 3U);
    EXPECT_EQ(requested_scopes[0], "a:one");
    EXPECT_EQ(requested_scopes[1], "b:two");
    EXPECT_EQ(requested_scopes[2], "a:three");
}

// A step-up whose challenge names a different authorization server, and which that server's user
// refuses, leaves the grant with the server that issued it: the next refresh sends the stored
// refresh token to that server, not to the one that refused.
TEST(AuthScopeStepUpTest, AFailedStepUpToAnotherServerKeepsRefreshingWithTheFirst) {
    asio::io_context io_ctx;
    LoopbackServer server_a(io_ctx);
    LoopbackServer server_b(io_ctx);
    const auto base_a = server_a.base_url();
    const auto base_b = server_b.base_url();

    server_a.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base_a + "/mcp"}, {"authorization_servers", json::array({base_a})}});
        }
        if (target == "/prm-step-up") {
            return json_response(
                {{"resource", base_a + "/mcp"}, {"authorization_servers", json::array({base_b})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base_a, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    server_b.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base_b, true));
        }
        if (target == "/token") {
            return json_response(
                {{"access_token", "b-access-token"}, {"token_type", "Bearer"}, {"expires_in", 3600}});
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server_a.serve(8));
    mcp_test::spawn_detached(io_ctx, server_b.serve(8));

    ManagerFixture fixture;
    fixture.config.server_url = base_a + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server_a.origin());
    fixture.config.policy.allowed_origins.push_back(server_b.origin());

    int consents = 0;
    auto callback = [&consents](const mcp::auth::AuthorizationRequest& request)
        -> mcp::Task<mcp::auth::AuthorizationResponse> {
        ++consents;
        mcp::auth::AuthorizationResponse response;
        response.state = request.state;
        response.iss = request.issuer;
        if (consents == 1) {
            response.code = "test-authorization-code";
        } else {
            response.error = "access_denied";
        }
        co_return response;
    };

    bool authorized = false;
    bool step_up_failed = false;
    bool refreshed = false;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store,
                                                     fixture.config, callback);
        const std::string challenge = R"(Bearer resource_metadata=")" + base_a + R"(/prm")";
        authorized = co_await manager.try_handle_challenge(challenge);
        const std::string step_up = R"(Bearer error="insufficient_scope", scope="more", )"
                                    R"(resource_metadata=")" +
                                    base_a + R"(/prm-step-up")";
        try {
            (void)co_await manager.try_handle_challenge(step_up);
        } catch (const std::exception&) {
            step_up_failed = true;
        }
        refreshed = co_await manager.try_refresh_token();
        server_a.close();
        server_b.close();
    });

    io_ctx.run();

    ASSERT_TRUE(authorized);
    ASSERT_TRUE(step_up_failed);
    EXPECT_TRUE(refreshed);
    for (const auto& body : server_b.bodies()) {
        EXPECT_EQ(body.find("granted-refresh-token"), std::string::npos) << body;
    }
    std::size_t refreshes_at_a = 0;
    for (const auto& body : server_a.bodies()) {
        if (body.find("grant_type=refresh_token") != std::string::npos) {
            ++refreshes_at_a;
        }
    }
    EXPECT_EQ(refreshes_at_a, 1U);
}

TEST(AuthScopeStepUpTest, CoalescesConcurrentChallengesIntoASingleAuthorizationFlow) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(10));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    const std::string header = R"(Bearer scope="mcp:basic", resource_metadata=")" + base + R"(/prm")";

    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));

    int completed = 0;
    int succeeded = 0;
    const auto challenger = [&]() -> mcp::Task<void> {
        const auto authorized = co_await manager->try_handle_challenge(header);
        succeeded += authorized ? 1 : 0;
        if (++completed == 2) {
            server.close();
        }
    };
    mcp_test::spawn_detached(io_ctx, challenger());
    mcp_test::spawn_detached(io_ctx, challenger());

    io_ctx.run();

    // Both callers are authorized, but only one of them ran a flow.
    EXPECT_EQ(completed, 2);
    EXPECT_EQ(succeeded, 2);
    EXPECT_EQ(requested_scopes.size(), 1U);
    EXPECT_EQ(store->load(config.server_url).has_value(), true);
}

TEST(AuthTransportCloseTest, CloseDuringDiscoveryAbortsTheStalledExchange) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    // The resource server answers instantly; only the metadata target it names stalls, so it is
    // discovery -- not the initial request -- that close() must abort.
    LoopbackServer resource_server(io_ctx);
    const auto resource_base = resource_server.base_url();
    resource_server.set_handler([&](const http::request<http::string_body>&) {
        http::response<http::string_body> challenge{http::status::unauthorized, 11};
        challenge.set(http::field::www_authenticate,
                      R"(Bearer resource_metadata=")" + stalling_base + R"(/prm")");
        return challenge;
    });
    mcp_test::spawn_detached(io_ctx, resource_server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = resource_base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins = {resource_base, stalling_base};
    policy.allow_plain_http_loopback = true;
    config.policy = policy;

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
    auto inner =
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), resource_base + "/mcp");
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(inner, manager);

    bool completed = false;
    bool timed_out = false;
    std::exception_ptr failure;

    // Declared before the work is spawned so the coroutine can cancel it on completion instead of
    // io_ctx.run() always waiting out the full watchdog window.
    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !completed) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            co_await transport->write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (...) {
            failure = std::current_exception();
        }
        completed = true;
        watchdog.cancel();
    });

    // Close once the write has had time to reach the stalled discovery fetch.
    asio::steady_timer closer(io_ctx);
    closer.expires_after(std::chrono::milliseconds(200));
    closer.async_wait([&](boost::system::error_code) {
        transport->close();
        resource_server.close();
    });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: close() did not unblock the stalled discovery exchange";
    EXPECT_TRUE(completed);
    EXPECT_NE(failure, nullptr);
    EXPECT_GE(stalling.accepted(), 1);
}

TEST(AuthTransportCloseTest, CloseDuringTokenExchangeAbortsTheStalledExchange) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    // Discovery and the consent redirect both succeed normally; only the token endpoint -- pointed
    // at the stalling server -- never answers, so close() must abort the token exchange itself.
    LoopbackServer resource_server(io_ctx);
    const auto resource_base = resource_server.base_url();
    resource_server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer resource_metadata=")" + resource_base + R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response({{"resource", resource_base + "/mcp"},
                                  {"authorization_servers", json::array({resource_base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            json metadata = auth_server_metadata(resource_base, true);
            metadata["token_endpoint"] = stalling_base + "/token";
            return json_response(metadata);
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, resource_server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = resource_base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins = {resource_base, stalling_base};
    policy.allow_plain_http_loopback = true;
    config.policy = policy;

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
    auto inner =
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), resource_base + "/mcp");
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(inner, manager);

    bool completed = false;
    bool timed_out = false;
    std::exception_ptr failure;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !completed) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            co_await transport->write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (...) {
            failure = std::current_exception();
        }
        completed = true;
        watchdog.cancel();
    });

    asio::steady_timer closer(io_ctx);
    closer.expires_after(std::chrono::milliseconds(200));
    closer.async_wait([&](boost::system::error_code) {
        transport->close();
        resource_server.close();
    });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: close() did not unblock the stalled token exchange";
    EXPECT_TRUE(completed);
    EXPECT_NE(failure, nullptr);
    EXPECT_GE(stalling.accepted(), 1);
}

// A follower must report the outcome of the flight it joined, with the leader's own failure, not the
// result of a later flight. The sequencing is arranged rather than raced:
//
//   1. The leader of flight one parks inside the application's authorization callback.
//   2. A follower joins flight one and parks on its timer.
//   3. That follower's own strand is then blocked, so its wake-up cannot be delivered.
//   4. The leader of flight one is released and fails with a distinctive message.
//   5. A second challenge runs to completion and SUCCEEDS.
//   6. Only then is the follower's strand released and its result read.
//
// At step 6 the follower must fail with flight one's message, not report flight two's success.
TEST(AuthTransportCloseTest, AFollowerReportsItsOwnFlightsFailureNotALaterFlightsSuccess) {
    constexpr int io_thread_count = 4;
    const std::string leader_failure_text = "flight one refused by the application callback";

    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm.json") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(6));

    // The first leader runs here, and so does the gate it parks on, so the gate is only ever
    // touched from one strand: expiring a timer from a thread other than the one waiting on it is
    // a data race.
    auto leader_strand = asio::make_strand(io_ctx);
    auto follower_strand = asio::make_strand(io_ctx);
    asio::steady_timer leader_gate(leader_strand, asio::steady_timer::time_point::max());

    std::atomic<int> callback_calls{0};
    std::promise<void> leader_parked_signal;
    auto leader_parked = leader_parked_signal.get_future();

    auto callback = [&](const mcp::auth::AuthorizationRequest& request)
        -> mcp::Task<mcp::auth::AuthorizationResponse> {
        if (callback_calls.fetch_add(1) == 0) {
            leader_parked_signal.set_value();
            boost::system::error_code ignored;
            co_await leader_gate.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
            throw std::runtime_error(leader_failure_text);
        }
        // The second challenge is a normal, successful authorization.
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(io_ctx.get_executor(), store,
                                                                          config, callback);
    const std::string header = R"(Bearer realm="mcp", resource_metadata=")" + base + R"(/prm.json")";

    std::promise<std::string> first_leader_signal;
    auto first_leader = first_leader_signal.get_future();
    std::promise<bool> second_leader_signal;
    auto second_leader = second_leader_signal.get_future();
    std::promise<std::pair<bool, std::string>> follower_signal;
    auto follower_result = follower_signal.get_future();

    std::promise<void> blocker_running_signal;
    auto blocker_running = blocker_running_signal.get_future();
    std::promise<void> blocker_release_signal;
    auto blocker_release = blocker_release_signal.get_future();

    std::atomic<bool> timed_out{false};
    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error) {
            timed_out.store(true);
            io_ctx.stop();
        }
    });

    std::vector<std::thread> runners;
    runners.reserve(io_thread_count);
    for (int index = 0; index < io_thread_count; ++index) {
        runners.emplace_back([&io_ctx]() { io_ctx.run(); });
    }

    mcp_test::spawn_detached(leader_strand, [&]() -> mcp::Task<void> {
        std::string message;
        try {
            (void)co_await manager->try_handle_challenge(header);
            message = "<no exception>";
        } catch (const std::exception& error) {
            message = error.what();
        }
        first_leader_signal.set_value(message);
    });

    ASSERT_EQ(leader_parked.wait_for(g_hang_guard), std::future_status::ready)
        << "the first leader never reached the authorization callback";

    // Spawned before the blocker is posted to the same strand, so the follower has already joined
    // the flight and suspended by the time the blocker takes the strand over. Joining happens
    // synchronously inside try_handle_challenge(), before the coroutine's first suspension.
    mcp_test::spawn_detached(follower_strand, [&]() -> mcp::Task<void> {
        bool authorized = false;
        std::string message;
        try {
            authorized = co_await manager->try_handle_challenge(header);
        } catch (const std::exception& error) {
            message = error.what();
        }
        follower_signal.set_value({authorized, message});
    });

    // Holds the follower's strand so its wake-up stays queued while the second flight runs and
    // finishes. This is what makes "a follower that wakes late" deterministic instead of a race.
    asio::post(follower_strand, [&]() {
        blocker_running_signal.set_value();
        blocker_release.wait();
    });
    ASSERT_EQ(blocker_running.wait_for(g_hang_guard), std::future_status::ready)
        << "the follower's strand was never taken over, so nothing was held back";

    // Release the first leader, which now fails.
    asio::post(leader_strand,
               [&leader_gate]() { leader_gate.expires_at(asio::steady_timer::time_point::min()); });
    ASSERT_EQ(first_leader.wait_for(g_hang_guard), std::future_status::ready);
    const auto first_message = first_leader.get();
    ASSERT_NE(first_message.find(leader_failure_text), std::string::npos)
        << "the first leader did not fail the way this test needs it to: " << first_message;

    // A second, successful flight: the result a manager-wide field would hand the follower.
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        bool authorized = false;
        try {
            authorized = co_await manager->try_handle_challenge(header);
        } catch (...) {
            authorized = false;
        }
        second_leader_signal.set_value(authorized);
    });
    ASSERT_EQ(second_leader.wait_for(g_hang_guard), std::future_status::ready);
    ASSERT_TRUE(second_leader.get())
        << "the second flight had to succeed for this test to mean anything";

    // Only now may the follower wake.
    blocker_release_signal.set_value();
    const auto follower_status = follower_result.wait_for(g_hang_guard);

    io_ctx.stop();
    for (auto& runner : runners) {
        runner.join();
    }

    ASSERT_FALSE(timed_out.load()) << "watchdog fired";
    ASSERT_EQ(follower_status, std::future_status::ready) << "the follower never woke";
    const auto [follower_authorized, follower_message] = follower_result.get();

    EXPECT_FALSE(follower_authorized)
        << "the follower reported the LATER flight's success for a flight that failed";
    EXPECT_NE(follower_message.find(leader_failure_text), std::string::npos)
        << "the follower did not surface its own leader's reason, it got: " << follower_message;
}

TEST(AuthTransportCloseTest, CloseWhileAFollowerIsParkedOnTheSingleFlightTimerWakesItWithAnError) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = stalling_base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins = {stalling_base};
    policy.allow_plain_http_loopback = true;
    config.policy = policy;

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));

    // Discovery itself is the stalled step: the leader parks inside it, and the follower parks on
    // the single-flight timer behind the leader.
    const std::string header = R"(Bearer resource_metadata=")" + stalling_base + R"(/prm")";

    bool leader_done = false;
    bool follower_done = false;
    bool timed_out = false;
    bool leader_authorized = false;
    bool follower_authorized = false;
    std::exception_ptr leader_failure;
    std::exception_ptr follower_failure;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !(leader_done && follower_done)) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            leader_authorized = co_await manager->try_handle_challenge(header);
        } catch (...) {
            leader_failure = std::current_exception();
        }
        leader_done = true;
        if (follower_done) {
            watchdog.cancel();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            follower_authorized = co_await manager->try_handle_challenge(header);
        } catch (...) {
            follower_failure = std::current_exception();
        }
        follower_done = true;
        if (leader_done) {
            watchdog.cancel();
        }
    });

    asio::steady_timer closer(io_ctx);
    closer.expires_after(std::chrono::milliseconds(200));
    closer.async_wait([&](boost::system::error_code) { manager->close(); });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: close() did not wake the parked follower";
    EXPECT_TRUE(leader_done);
    EXPECT_TRUE(follower_done);
    EXPECT_FALSE(leader_authorized);
    EXPECT_FALSE(follower_authorized);
    // The follower gets a clear error, not the leader's misleading "not authorized" outcome.
    EXPECT_NE(follower_failure, nullptr);
    EXPECT_NE(leader_failure, nullptr);
}

// Stalls the leader where abort_pending() cannot reach -- the application's consent callback -- and
// races close() against a follower joining the same flight from a second OS thread, so the follower's
// join and its flight->async_wait() registration are not guaranteed to have both completed before
// close() runs. A bare flight->cancel() is a no-op against a wait that has not started, which would
// hang; expires_at(time_point::min()) makes a wait registered after the call complete immediately.
TEST(AuthTransportCloseTest,
     CloseWhileALeaderIsParkedInTheApplicationConsentCallbackWakesAFollowerWithAnError) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();

    // Never returns, modelling an application consent prompt nobody has answered yet. Signals
    // `leader_parked_signal` right before parking, so the main thread knows `flight` already exists
    // (it is created earlier still, synchronously, before discovery even starts) and the leader has
    // reached the one phase this manager cannot itself abort. The leader is deliberately left parked
    // here, leaked into the stopped io_context, for the rest of the test: only the follower's release
    // is under test, so nothing below joins or waits on the leader's own coroutine.
    std::promise<void> leader_parked_signal;
    auto leader_parked = leader_parked_signal.get_future();
    auto callback =
        [&io_ctx, &leader_parked_signal](
            const mcp::auth::AuthorizationRequest&) -> mcp::Task<mcp::auth::AuthorizationResponse> {
        leader_parked_signal.set_value();
        asio::steady_timer never(io_ctx, asio::steady_timer::time_point::max());
        boost::system::error_code ignored;
        co_await never.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
        co_return mcp::auth::AuthorizationResponse{};
    };

    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(io_ctx.get_executor(), store,
                                                                          config, callback);
    const std::string header = R"(Bearer resource_metadata=")" + base + R"(/prm")";

    // A single follower rarely lands in the gap between joining the flight and registering its wait,
    // since the runner thread's start, discovery and wake-up take far longer than close()'s own few
    // instructions. A burst of followers posted individually and racing the same close() call from a
    // second thread gives that narrow window many chances per run.
    constexpr int follower_count = 200;
    std::vector<bool> follower_authorized(follower_count, false);
    std::vector<std::exception_ptr> follower_failure(follower_count);
    int followers_done = 0;
    bool timed_out = false;
    std::exception_ptr leader_failure;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && followers_done < follower_count) {
            timed_out = true;
        }
        io_ctx.stop();
    });

    // asio::detached swallows an uncaught exception silently, which would otherwise leave
    // `leader_parked_signal` unfulfilled forever with nothing left to explain why; captured here
    // purely as a diagnostic in case discovery itself fails.
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            (void)co_await manager->try_handle_challenge(header);
        } catch (...) {
            leader_failure = std::current_exception();
        }
    });

    std::thread runner([&io_ctx]() { io_ctx.run(); });
    // Bounded even though discovery against this instant loopback server should resolve in well
    // under a millisecond: nothing here may block the main thread indefinitely, since a stall here
    // would sit outside the io_context's own watchdog entirely.
    const auto parked_status = leader_parked.wait_for(g_hang_guard);

    if (parked_status == std::future_status::ready) {
        for (int index = 0; index < follower_count; ++index) {
            asio::post(io_ctx, [&, index]() {
                mcp_test::spawn_detached(io_ctx, [&, index]() -> mcp::Task<void> {
                    try {
                        follower_authorized[index] = co_await manager->try_handle_challenge(header);
                    } catch (...) {
                        follower_failure[index] = std::current_exception();
                    }
                    if (++followers_done == follower_count) {
                        io_ctx.stop();
                    }
                });
            });
        }
        // No synchronization beyond the manager's own: this call races the followers' posts from a
        // thread that does not run the io_context, as an application thread tearing down a transport
        // does.
        manager->close();
    }

    runner.join();

    ASSERT_EQ(parked_status, std::future_status::ready)
        << "leader never reached the consent callback (discovery failed? "
        << (leader_failure ? "yes, see leader_failure" : "no exception captured");
    ASSERT_FALSE(timed_out) << "watchdog: close() did not wake every follower (" << followers_done
                            << "/" << follower_count << " woke up)";
    EXPECT_EQ(followers_done, follower_count);
    for (int index = 0; index < follower_count; ++index) {
        EXPECT_FALSE(follower_authorized[index]) << "follower " << index;
        EXPECT_NE(follower_failure[index], nullptr) << "follower " << index;
    }
}

// The single-flight timer's two touch points -- expire_flight()'s expires_at() and a follower's
// async_wait() in await_in_flight() -- run synchronously on whatever thread calls them, and a
// steady_timer is not safe for concurrent use. Two things are needed to reach the window:
//
//   * The io_context runs on several threads, so the two calls can execute at the same instant.
//   * Followers keep arriving while close() lands: close() sets `closed` first, so a follower
//     spawned afterwards throws in handle_challenge() without reaching the timer. Only one that
//     read `flight` before `closed` was set and calls async_wait() after expire_flight() ran is in
//     the gap.
//
// Unserialised, ThreadSanitizer reports the race; without a sanitizer a follower whose wait was
// enqueued at time_point::max() is never woken, and the watchdog fires.
TEST(AuthTransportCloseTest, CloseWakesEveryFollowerWhileTheyKeepArrivingOnAMultiThreadedIoContext) {
    constexpr int io_thread_count = 4;
    // A strand serialises its own followers but not the followers on the other strands, so several
    // strands give the narrow window many independent chances per run.
    constexpr int follower_strand_count = 4;
    constexpr int follower_count = 3000;
    constexpr auto close_delay = std::chrono::microseconds(300);

    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();

    // Parks forever, modelling an application consent prompt nobody has answered, so the flight
    // stays open for followers to coalesce onto. Deliberately leaked into the stopped io_context
    // exactly as the single-threaded consent test leaks it: releasing a parked leader is not what
    // this test covers.
    std::promise<void> leader_parked_signal;
    auto leader_parked = leader_parked_signal.get_future();
    auto callback =
        [&io_ctx, &leader_parked_signal](
            const mcp::auth::AuthorizationRequest&) -> mcp::Task<mcp::auth::AuthorizationResponse> {
        leader_parked_signal.set_value();
        asio::steady_timer never(io_ctx, asio::steady_timer::time_point::max());
        boost::system::error_code ignored;
        co_await never.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
        co_return mcp::auth::AuthorizationResponse{};
    };

    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(io_ctx.get_executor(), store,
                                                                          config, callback);
    const std::string header = R"(Bearer resource_metadata=")" + base + R"(/prm")";

    // Counters rather than per-index vectors: these are written from four io threads at once, and
    // std::vector<bool> packs its elements into shared words, which would be a race in the test
    // itself rather than in the code under test.
    std::atomic<int> followers_done{0};
    std::atomic<int> followers_failed{0};
    std::atomic<int> followers_authorized{0};
    std::atomic<int> resumed_off_own_strand{0};
    std::atomic<bool> timed_out{false};
    std::exception_ptr leader_failure;

    // Each follower runs on one of these, standing in for the strand a real caller is on: Client
    // spawns its write onto its own strand and SerializedTransportWriter builds another to
    // serialise writes. Declared out here so the follower coroutines can still name their own
    // strand after the block below has ended.
    std::vector<asio::strand<asio::io_context::executor_type>> strands;
    strands.reserve(follower_strand_count);
    for (int index = 0; index < follower_strand_count; ++index) {
        strands.push_back(asio::make_strand(io_ctx));
    }

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && followers_done.load() < follower_count) {
            timed_out.store(true);
        }
        io_ctx.stop();
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            (void)co_await manager->try_handle_challenge(header);
        } catch (...) {
            leader_failure = std::current_exception();
        }
    });

    std::vector<std::thread> runners;
    runners.reserve(io_thread_count);
    for (int index = 0; index < io_thread_count; ++index) {
        runners.emplace_back([&io_ctx]() { io_ctx.run(); });
    }

    const auto parked_status = leader_parked.wait_for(g_hang_guard);

    std::thread feeder;
    if (parked_status == std::future_status::ready) {
        feeder = std::thread([&]() {
            for (int index = 0; index < follower_count; ++index) {
                const int strand_index = index % follower_strand_count;
                mcp_test::spawn_detached(strands[strand_index], [&, strand_index]() -> mcp::Task<void> {
                    try {
                        if (co_await manager->try_handle_challenge(header)) {
                            followers_authorized.fetch_add(1);
                        }
                    } catch (...) {
                        followers_failed.fetch_add(1);
                    }
                    // await_in_flight() initiates its wait on the manager's flight strand, so
                    // the continuation has to be handed back to the follower's own executor;
                    // AFollowerReleasedFromTheSingleFlightTimerResumesOnItsOwnStrand below
                    // covers this unconditionally.
                    if (!strands[strand_index].running_in_this_thread()) {
                        resumed_off_own_strand.fetch_add(1);
                    }
                    if (followers_done.fetch_add(1) + 1 == follower_count) {
                        io_ctx.stop();
                    }
                });
            }
        });

        // No synchronization beyond what the manager itself provides, from a thread that is not
        // running the io_context: this is how an application tears a transport down. The delay
        // decides where in the still-draining follower stream close() lands.
        std::this_thread::sleep_for(close_delay);
        manager->close();
        feeder.join();
    }

    for (auto& runner : runners) {
        runner.join();
    }

    ASSERT_EQ(parked_status, std::future_status::ready)
        << "leader never reached the consent callback (discovery failed? "
        << (leader_failure ? "yes, see leader_failure" : "no exception captured") << ")";
    ASSERT_FALSE(timed_out.load())
        << "watchdog: a follower was left parked on the single-flight timer (" << followers_done.load()
        << "/" << follower_count << " woke up)";
    EXPECT_EQ(followers_done.load(), follower_count);
    // Every follower either joined the flight and was released by close(), or arrived after
    // `closed` was set and threw straight away. Neither outcome authorizes anything: the leader
    // never got past the consent callback.
    EXPECT_EQ(followers_authorized.load(), 0);
    EXPECT_EQ(followers_failed.load(), follower_count);
    EXPECT_EQ(resumed_off_own_strand.load(), 0)
        << "a follower resumed off the strand it was spawned on: await_in_flight() left the caller "
           "on the manager's flight strand instead of handing it back";
}

// await_in_flight() initiates its wait on the manager's flight strand, which takes the follower off
// the executor it was spawned on. Everything after that wait has to come back: Client and
// SerializedTransportWriter each serialise writes on a strand of their own, and a continuation left
// on the flight strand would bypass both. Exactly one follower is used, proven to have parked before
// close() runs, so the executor assertion is unconditional.
TEST(AuthTransportCloseTest, AFollowerReleasedFromTheSingleFlightTimerResumesOnItsOwnStrand) {
    constexpr int io_thread_count = 4;

    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();

    std::promise<void> leader_parked_signal;
    auto leader_parked = leader_parked_signal.get_future();
    auto callback =
        [&io_ctx, &leader_parked_signal](
            const mcp::auth::AuthorizationRequest&) -> mcp::Task<mcp::auth::AuthorizationResponse> {
        leader_parked_signal.set_value();
        asio::steady_timer never(io_ctx, asio::steady_timer::time_point::max());
        boost::system::error_code ignored;
        co_await never.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
        co_return mcp::auth::AuthorizationResponse{};
    };

    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(io_ctx.get_executor(), store,
                                                                          config, callback);
    const std::string header = R"(Bearer resource_metadata=")" + base + R"(/prm")";

    // The follower's own strand, standing in for a real caller's.
    auto follower_strand = asio::make_strand(io_ctx);

    std::atomic<bool> follower_done{false};
    std::atomic<bool> follower_threw{false};
    std::atomic<bool> follower_on_own_strand{false};
    std::atomic<bool> timed_out{false};
    std::exception_ptr leader_failure;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !follower_done.load()) {
            timed_out.store(true);
        }
        io_ctx.stop();
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            (void)co_await manager->try_handle_challenge(header);
        } catch (...) {
            leader_failure = std::current_exception();
        }
    });

    std::vector<std::thread> runners;
    runners.reserve(io_thread_count);
    for (int index = 0; index < io_thread_count; ++index) {
        runners.emplace_back([&io_ctx]() { io_ctx.run(); });
    }

    const auto parked_status = leader_parked.wait_for(g_hang_guard);

    bool follower_was_parked = false;
    if (parked_status == std::future_status::ready) {
        mcp_test::spawn_detached(follower_strand, [&]() -> mcp::Task<void> {
            try {
                (void)co_await manager->try_handle_challenge(header);
            } catch (...) {
                follower_threw.store(true);
            }
            follower_on_own_strand.store(follower_strand.running_in_this_thread());
            follower_done.store(true);
            io_ctx.stop();
        });

        // Long enough for the follower to join the flight and register its wait. What makes this
        // deterministic is not the sleep but the check after it: if the follower had returned
        // without parking, it would already be done.
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        follower_was_parked = !follower_done.load();

        manager->close();
    }

    for (auto& runner : runners) {
        runner.join();
    }

    ASSERT_EQ(parked_status, std::future_status::ready)
        << "leader never reached the consent callback (discovery failed? "
        << (leader_failure ? "yes, see leader_failure" : "no exception captured") << ")";
    ASSERT_TRUE(follower_was_parked)
        << "the follower finished before close() ran, so it never parked on the single-flight "
           "timer and this test proves nothing";
    ASSERT_FALSE(timed_out.load()) << "watchdog: close() never woke the parked follower";
    EXPECT_TRUE(follower_threw.load()) << "a follower released by close() must report an error";
    EXPECT_TRUE(follower_on_own_strand.load())
        << "the follower resumed off the strand it was spawned on: await_in_flight() left it on "
           "the manager's flight strand instead of handing it back";
}

// flight->expires_at()/cancel() in close() and flight->async_wait() in await_in_flight() touch
// the same non-thread-safe timer object; close() reaches it synchronously from whatever thread the
// application calls OAuthClientTransport::close() from, which is not necessarily the thread running
// the io_context. Runs the io_context on its own thread and calls close() from the main thread with
// no synchronization beyond the manager's own, while a flow is genuinely in flight. Boost.Asio's
// timer and socket types are not safe under concurrent access from two threads, so this is the
// shape a sanitizer build targets.
TEST(AuthTransportCloseTest, CloseFromAnotherThreadWhileAuthorizationIsInFlightTerminatesCleanly) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    LoopbackServer resource_server(io_ctx);
    const auto resource_base = resource_server.base_url();
    resource_server.set_handler([&](const http::request<http::string_body>&) {
        http::response<http::string_body> challenge{http::status::unauthorized, 11};
        challenge.set(http::field::www_authenticate,
                      R"(Bearer resource_metadata=")" + stalling_base + R"(/prm")");
        return challenge;
    });
    mcp_test::spawn_detached(io_ctx, resource_server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = resource_base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins = {resource_base, stalling_base};
    policy.allow_plain_http_loopback = true;
    config.policy = policy;

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
    auto inner =
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), resource_base + "/mcp");
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(inner, manager);

    bool completed = false;
    bool timed_out = false;
    std::exception_ptr failure;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !completed) {
            timed_out = true;
        }
        io_ctx.stop();
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            co_await transport->write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (...) {
            failure = std::current_exception();
        }
        completed = true;
        io_ctx.stop();
    });

    std::thread runner([&io_ctx]() { io_ctx.run(); });

    // Wait until the discovery fetch has connected to the stalling server (a fixed head start is
    // not enough under sanitizer slowdown), then close from a thread that never runs the io_context.
    const bool reached_stall = eventually([&] { return stalling.accepted() >= 1; });
    transport->close();
    resource_server.close();

    runner.join();

    ASSERT_TRUE(reached_stall)
        << "the flow never reached the stalling discovery server, so close() raced nothing";
    ASSERT_FALSE(timed_out) << "watchdog: close() from another thread did not unblock the flow";
    EXPECT_TRUE(completed);
    EXPECT_NE(failure, nullptr);
    EXPECT_GE(stalling.accepted(), 1);
}

// Between the per-hop latch check and the socket opening inside async_connect() an exchange has
// nothing live for abort_pending() to close, so connect() re-reads the latch once the addresses are
// known. The resolver hook runs synchronously at exactly that point. The fetch reports
// operation_aborted either way, so the oracle is the listener's accept queue: a probe connected after
// the fetch has failed must be the first connection the listener hands out.
TEST(AuthTransportCloseTest, AbortBetweenResolutionAndConnectOpensNoConnection) {
    asio::io_context io_ctx;
    asio::ip::tcp::acceptor acceptor(io_ctx, {asio::ip::make_address("127.0.0.1"), 0});
    const auto listening = acceptor.local_endpoint();
    const auto base = "http://127.0.0.1:" + std::to_string(listening.port());

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    client->set_metadata_policy(loopback_policy(base));

    int resolver_calls = 0;
    auto* raw_client = client.get();
    client->set_host_resolver([&resolver_calls, raw_client](const std::string&, const std::string&) {
        ++resolver_calls;
        raw_client->abort_pending();
        return std::vector<std::string>{"127.0.0.1"};
    });

    bool completed = false;
    bool timed_out = false;
    boost::system::error_code fetch_error;
    asio::ip::tcp::endpoint probe_endpoint;
    asio::ip::tcp::endpoint first_accepted_endpoint;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !completed) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            (void)co_await client->get_json(base + "/prm");
        } catch (const boost::system::system_error& error) {
            fetch_error = error.code();
        }

        asio::ip::tcp::socket probe(io_ctx);
        co_await probe.async_connect(listening, asio::use_awaitable);
        probe_endpoint = probe.local_endpoint();

        asio::ip::tcp::socket accepted(io_ctx);
        co_await acceptor.async_accept(accepted, first_accepted_endpoint, asio::use_awaitable);

        completed = true;
        watchdog.cancel();
    });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: the aborted fetch or the probe connection never finished";
    ASSERT_TRUE(completed);
    EXPECT_EQ(resolver_calls, 1) << "the abort must have been issued from inside connect()";
    EXPECT_TRUE(fetch_error == asio::error::operation_aborted) << fetch_error.message();
    EXPECT_EQ(first_accepted_endpoint, probe_endpoint)
        << "the exchange opened a connection after abort_pending() had already run: the listener "
           "accepted it ahead of the probe";
}

#ifdef __linux__

// The window the test above pins, reached with the system resolver and close() called from a thread
// that does not run the io_context. Asio's resolver thread checks its cancel token once, before
// getaddrinfo(), so a close() arriving during that call can cancel neither the resolve nor a socket
// that is not open yet. The gate holds the lookup inside getaddrinfo() until the abort has run, so
// the flow resumes with usable addresses on a closed transport and must stop there; without the latch
// check in connect() it would block on the stalling server until the HTTP timeout.
TEST(AuthTransportCloseTest, CloseWhileTheResolverIsPastItsCancelCheckOpensNoConnection) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    LoopbackServer resource_server(io_ctx);
    const auto resource_base = resource_server.base_url();
    resource_server.set_handler([&](const http::request<http::string_body>&) {
        http::response<http::string_body> challenge{http::status::unauthorized, 11};
        challenge.set(http::field::www_authenticate,
                      R"(Bearer resource_metadata=")" + stalling_base + R"(/prm")");
        return challenge;
    });
    mcp_test::spawn_detached(io_ctx, resource_server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = resource_base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins = {resource_base, stalling_base};
    policy.allow_plain_http_loopback = true;
    config.policy = policy;

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
    auto inner =
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), resource_base + "/mcp");
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(inner, manager);

    // Only the discovery fetch resolves the stalling server's port, so only that lookup is held.
    resolve_gate().arm(stalling.port());

    std::exception_ptr failure;
    std::promise<void> flow_done;
    auto flow_finished = flow_done.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            co_await transport->write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (...) {
            failure = std::current_exception();
        }
        flow_done.set_value();
    });

    std::thread runner([&io_ctx]() { io_ctx.run(); });

    const auto limit = g_hang_guard;
    const bool lookup_held = resolve_gate().wait_until_entered(limit);

    // close() posts its abort to the io_context. Two further hops through the same queue cannot
    // complete before it has, including when the abort had to wait its turn on the client's strand.
    std::promise<void> abort_done;
    auto abort_finished = abort_done.get_future();
    bool abort_ran = false;
    if (lookup_held) {
        transport->close();
        asio::post(io_ctx, [&]() { asio::post(io_ctx, [&]() { abort_done.set_value(); }); });
        abort_ran = abort_finished.wait_for(limit) == std::future_status::ready;
    }

    resolve_gate().release();
    const bool finished = flow_finished.wait_for(limit) == std::future_status::ready;

    // Everything below reads state the runner thread wrote, so it stops first.
    io_ctx.stop();
    runner.join();

    ASSERT_TRUE(lookup_held) << "the discovery fetch never reached getaddrinfo()";
    ASSERT_TRUE(abort_ran) << "the abort posted by close() never ran on the io_context";
    EXPECT_TRUE(finished) << "close() was lost: the flow resumed from the lookup after the "
                             "transport closed and is still running";
    EXPECT_EQ(stalling.accepted(), 0)
        << "the flow connected to the metadata server after the transport had closed";
    if (finished) {
        EXPECT_NE(failure, nullptr) << "a flow cut short by close() must report an error";
    }
}

namespace {

/// One request against a stalling server on an io_context run by two threads, with
/// abort_pending() called while one of them is inside the socket() call that opens the exchange's
/// connection. `request` issues it, and opens `sockets_before_the_held_one` connections first.
///
/// The exchange has passed its last latch check, so only the posted close can stop it. Because the
/// exchange runs on the client's strand, the close runs once the exchange next suspends, with the
/// socket open; off the strand the second io thread would run it with nothing to close, and the
/// exchange would block on the stalling server until the HTTP timeout.
void expect_abort_during_socket_open_stops_the_exchange(
    asio::io_context& io_ctx, const std::shared_ptr<mcp::auth::OAuthHttpClient>& client,
    std::function<mcp::Task<void>()> request, int sockets_before_the_held_one = 0) {
    socket_gate().arm(sockets_before_the_held_one);

    boost::system::error_code request_error;
    std::promise<void> request_done;
    auto request_finished = request_done.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            co_await request();
        } catch (const boost::system::system_error& error) {
            request_error = error.code();
        } catch (...) {
        }
        request_done.set_value();
    });

    std::thread first_runner([&io_ctx]() { io_ctx.run(); });
    std::thread second_runner([&io_ctx]() { io_ctx.run(); });

    const auto limit = g_hang_guard;
    const bool open_held = socket_gate().wait_until_entered(limit);

    // One io thread is parked in socket(), so the other runs everything posted from here, in
    // order: a close that could run at all has run by the time the marker behind it does.
    std::promise<void> marker_done;
    auto marker_finished = marker_done.get_future();
    bool marker_ran = false;
    if (open_held) {
        client->abort_pending();
        asio::post(io_ctx, [&]() { marker_done.set_value(); });
        marker_ran = marker_finished.wait_for(limit) == std::future_status::ready;
    }

    socket_gate().release();
    const bool finished = request_finished.wait_for(limit) == std::future_status::ready;

    // Everything below reads state the runner threads wrote, so they stop first.
    io_ctx.stop();
    first_runner.join();
    second_runner.join();

    ASSERT_TRUE(open_held) << "the exchange never reached socket()";
    ASSERT_TRUE(marker_ran) << "the second io thread never ran the marker posted after the abort";
    ASSERT_TRUE(finished) << "abort_pending() was lost: its close ran while the exchange was "
                             "opening its socket on another thread, and the exchange is still "
                             "running";
    EXPECT_TRUE(request_error == asio::error::operation_aborted) << request_error.message();
}

}  // namespace

TEST(AuthTransportCloseTest, AbortWhileAnotherIoThreadOpensTheSocketStopsAGet) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto base = stalling.base_url();

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    client->set_metadata_policy(loopback_policy(base));

    expect_abort_during_socket_open_stops_the_exchange(
        io_ctx, client, [&]() -> mcp::Task<void> { (void)co_await client->get_json(base + "/prm"); });
}

// A redirect is followed on a fresh socket, opened long after the exchange first reached the
// strand. The first hop's socket() passes the gate and the second hop's is held.
TEST(AuthTransportCloseTest, AbortWhileAnotherIoThreadOpensTheSocketStopsARedirectHop) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    LoopbackServer redirecting(io_ctx);
    const auto base = redirecting.base_url();
    redirecting.set_handler([&](const http::request<http::string_body>&) {
        http::response<http::string_body> redirect{http::status::found, 11};
        redirect.set(http::field::location, stalling_base + "/prm");
        return redirect;
    });
    mcp_test::spawn_detached(io_ctx, redirecting.serve(1));

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins = {base, stalling_base};
    policy.allow_plain_http_loopback = true;
    client->set_metadata_policy(policy);

    expect_abort_during_socket_open_stops_the_exchange(
        io_ctx, client, [&]() -> mcp::Task<void> { (void)co_await client->get_json(base + "/prm"); },
        1);
}

TEST(AuthTransportCloseTest, AbortWhileAnotherIoThreadOpensTheSocketStopsAJsonPost) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto base = stalling.base_url();

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    client->set_metadata_policy(loopback_policy(base));

    const json registration = {{"client_name", "test"}};
    expect_abort_during_socket_open_stops_the_exchange(io_ctx, client, [&]() -> mcp::Task<void> {
        (void)co_await client->post_json(base + "/register", registration);
    });
}

TEST(AuthTransportCloseTest, AbortWhileAnotherIoThreadOpensTheSocketStopsATokenRequest) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto base = stalling.base_url();

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    client->set_metadata_policy(loopback_policy(base));

    mcp::auth::OAuthConfig config;
    config.client_id = "test-client";
    config.token_endpoint = base + "/token";

    expect_abort_during_socket_open_stops_the_exchange(io_ctx, client, [&]() -> mcp::Task<void> {
        (void)co_await client->refresh_token(config, "refresh-token");
    });
}

#endif  // __linux__

// abort_pending() against exchanges at every stage of their life, on an io_context run by three
// threads and with nothing ordering the two: each abort is issued a varying few microseconds after
// its request starts. The exchange and the close abort_pending() posts touch the same socket, so
// they must never run at the same time. The assertions hold either way; the oracle for that
// property is ThreadSanitizer, which reports the two colliding unless both run on the client's
// strand.
TEST(AuthTransportCloseTest, AbortRacingExchangesOnThreeIoThreadsEndsEveryRequest) {
    asio::io_context io_ctx;
    auto work = asio::make_work_guard(io_ctx);

    // Accepts and immediately drops every connection, so an exchange the abort misses still ends.
    asio::ip::tcp::acceptor acceptor(io_ctx, {asio::ip::make_address("127.0.0.1"), 0});
    const auto base = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        for (;;) {
            boost::system::error_code accept_error;
            auto socket =
                co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, accept_error));
            if (accept_error) {
                co_return;
            }
        }
    });

    std::vector<std::thread> runners;
    for (int index = 0; index < 3; ++index) {
        runners.emplace_back([&io_ctx]() { io_ctx.run(); });
    }

    const int requests = 2000;
    int ended = 0;
    for (int index = 0; index < requests; ++index) {
        auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
        client->set_metadata_policy(loopback_policy(base));

        std::promise<void> request_done;
        auto request_finished = request_done.get_future();
        mcp_test::spawn_detached(io_ctx, [&, client]() -> mcp::Task<void> {
            try {
                (void)co_await client->get_json(base + "/prm");
            } catch (...) {
            }
            request_done.set_value();
        });

        const auto strike =
            std::chrono::steady_clock::now() + std::chrono::microseconds((index * 13) % 400);
        while (std::chrono::steady_clock::now() < strike) {
        }
        client->abort_pending();

        if (request_finished.wait_for(g_hang_guard) != std::future_status::ready) {
            break;
        }
        ++ended;
    }

    io_ctx.stop();
    for (auto& runner : runners) {
        runner.join();
    }

    EXPECT_EQ(ended, requests) << "a request neither completed nor was aborted";
}

// A request runs on the client's strand, and its caller is resumed off it. A caller left on the
// strand would hold it for as long as it kept running, and a caller that blocks there -- here, on
// a gate the test holds -- would stall every other request the client has, along with the close
// abort_pending() posts, until it let go.
TEST(AuthHttpClientExecutorTest, ACallerThatBlocksAfterARequestDoesNotStallTheClient) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler(
        [](const http::request<http::string_body>&) { return json_response({{"ok", true}}); });
    mcp_test::spawn_detached(io_ctx, server.serve(2));

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    client->set_metadata_policy(loopback_policy(base));

    std::promise<void> first_resumed;
    auto first_has_resumed = first_resumed.get_future();
    std::promise<void> release_first;
    auto first_released = release_first.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            (void)co_await client->get_json(base + "/first");
        } catch (...) {
        }
        first_resumed.set_value();
        // Blocks the io thread it resumed on, as a caller doing synchronous work would.
        (void)first_released.wait_for(g_release_guard);
    });

    std::thread first_runner([&io_ctx]() { io_ctx.run(); });
    std::thread second_runner([&io_ctx]() { io_ctx.run(); });

    const auto limit = g_hang_guard;
    const bool resumed = first_has_resumed.wait_for(limit) == std::future_status::ready;

    std::promise<void> second_done;
    auto second_finished = second_done.get_future();
    bool finished = false;
    if (resumed) {
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            try {
                (void)co_await client->get_json(base + "/second");
            } catch (...) {
            }
            second_done.set_value();
        });
        finished = second_finished.wait_for(limit) == std::future_status::ready;
    }

    release_first.set_value();
    io_ctx.stop();
    first_runner.join();
    second_runner.join();

    ASSERT_TRUE(resumed) << "the first request never returned to its caller";
    EXPECT_TRUE(finished) << "a second request could not run while the first request's caller was "
                             "blocked: that caller was resumed on the client's strand";
}

#if BOOST_VERSION >= 107700

namespace {

struct CancelledCallerOutcome {
    bool resumed{false};
    bool has_result{false};
    boost::system::error_code error;
    /// Whether the caller's later awaits still throw once it is cancelled, read after the request.
    bool still_throws_if_cancelled{false};
    bool second_request_finished{false};
};

/// Cancel a caller while its request is running, then let it block where it resumes and issue a
/// second request behind it. The cancellation is emitted from the resolver hook, which runs on the
/// client's strand in the middle of the exchange, so it lands at an exact place.
///
/// The caller accepts every kind of cancellation; the exchange keeps the default and reacts to
/// terminal cancellation only. A terminal cancellation therefore ends the exchange, and a total one
/// marks the caller cancelled while the exchange runs to completion.
CancelledCallerOutcome cancel_a_caller_mid_request(asio::cancellation_type type) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler(
        [](const http::request<http::string_body>&) { return json_response({{"ok", true}}); });
    mcp_test::spawn_detached(io_ctx, server.serve(1));

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    client->set_metadata_policy(loopback_policy(base));

    asio::cancellation_signal cancel;
    client->set_host_resolver([&cancel, type](const std::string&, const std::string&) {
        cancel.emit(type);
        return std::vector<std::string>{"127.0.0.1"};
    });

    CancelledCallerOutcome outcome;
    std::promise<void> first_resumed;
    auto first_has_resumed = first_resumed.get_future();
    std::promise<void> release_first;
    auto first_released = release_first.get_future();
    asio::co_spawn(
        io_ctx,
        [&]() -> mcp::Task<void> {
            co_await asio::this_coro::reset_cancellation_state(asio::enable_total_cancellation());
            try {
                (void)co_await client->get_json(base + "/first");
                outcome.has_result = true;
            } catch (const boost::system::system_error& error) {
                outcome.error = error.code();
            } catch (...) {
            }
            outcome.still_throws_if_cancelled = co_await asio::this_coro::throw_if_cancelled();
            first_resumed.set_value();
            // Blocks the io thread it resumed on, as a caller doing synchronous work would.
            (void)first_released.wait_for(g_release_guard);
        },
        asio::bind_cancellation_slot(cancel.slot(), asio::detached));

    std::thread first_runner([&io_ctx]() { io_ctx.run(); });
    std::thread second_runner([&io_ctx]() { io_ctx.run(); });

    const auto limit = g_hang_guard;
    outcome.resumed = first_has_resumed.wait_for(limit) == std::future_status::ready;

    std::promise<void> second_done;
    auto second_finished = second_done.get_future();
    if (outcome.resumed) {
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            try {
                // Outside the policy's origins: refused on the client's strand, with no
                // lookup, so it ends at once unless something is holding that strand.
                (void)co_await client->get_json("http://192.0.2.1/second");
            } catch (...) {
            }
            second_done.set_value();
        });
        outcome.second_request_finished = second_finished.wait_for(limit) == std::future_status::ready;
    }

    release_first.set_value();
    io_ctx.stop();
    first_runner.join();
    second_runner.join();
    return outcome;
}

}  // namespace

// Cancelling the caller cancels its exchange, and the caller still leaves the client's strand
// before it runs again. co_await throws for a cancelled coroutine before initiating anything, so
// the post that takes the caller off the strand has to be made with that switched off.
TEST(AuthHttpClientExecutorTest, ACancelledCallerThatBlocksDoesNotStallTheClient) {
    const auto outcome = cancel_a_caller_mid_request(asio::cancellation_type::terminal);

    ASSERT_TRUE(outcome.resumed) << "the cancelled request never returned to its caller";
    EXPECT_FALSE(outcome.has_result);
    EXPECT_TRUE(outcome.error == asio::error::operation_aborted) << outcome.error.message();
    EXPECT_TRUE(outcome.still_throws_if_cancelled)
        << "the request left the caller's coroutine ignoring its own cancellation";
    EXPECT_TRUE(outcome.second_request_finished)
        << "a second request could not run while the cancelled caller was blocked: that caller "
           "was resumed on the client's strand";
}

// A cancellation the exchange does not react to leaves it to finish, and what it fetched is still
// the caller's answer: leaving the strand must not turn a completed result into operation_aborted.
TEST(AuthHttpClientExecutorTest, AResultThatCompletedDespiteACancellationIsDelivered) {
    const auto outcome = cancel_a_caller_mid_request(asio::cancellation_type::total);

    ASSERT_TRUE(outcome.resumed) << "the request never returned to its caller";
    EXPECT_TRUE(outcome.has_result)
        << "the completed result was replaced by: " << outcome.error.message();
    EXPECT_TRUE(outcome.still_throws_if_cancelled)
        << "the request left the caller's coroutine ignoring its own cancellation";
    EXPECT_TRUE(outcome.second_request_finished)
        << "a second request could not run while the cancelled caller was blocked: that caller "
           "was resumed on the client's strand";
}

#endif  // BOOST_VERSION >= 107700

// The closed check and the flight read-or-create share one critical section in handle_challenge().
// Split across two, a request that passed the check before close() ran could still create a fresh
// flight and run a full authorization flow after the transport had closed. One lock closes that
// window outright: a manager that is already closed refuses a new challenge before it does anything
// else, including the discovery fetch this asserts never happens.
//
// Authenticator::try_handle_challenge() is a coroutine on the virtual this overrides, so its contract
// is the lazy one: building the awaitable does nothing, and any error surfaces from the await.
// Impl::handle_challenge() contains no co_await or co_return, which makes it a plain function
// returning an awaitable, so a bare `throw` in its body would fire when try_handle_challenge() is
// *called* instead. A caller that builds the awaitable first and awaits it later -- or stores it, or
// hands it to a combinator -- would see the exception escape outside whatever try/catch was wrapped
// around the await.
TEST(AuthTransportCloseTest, ChallengeOnAClosedManagerThrowsFromTheAwaitNotFromTheCall) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler([&base](const http::request<http::string_body>&) {
        return json_response(
            {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));

    manager->close();
    // Well formed, so it is the closed check that refuses this and not the challenge parse.
    const std::string header = R"(Bearer resource_metadata=")" + base + R"(/prm")";

    std::optional<mcp::Task<bool>> pending;
    bool threw_from_the_call = false;
    try {
        pending.emplace(manager->try_handle_challenge(header));
    } catch (...) {
        threw_from_the_call = true;
    }
    EXPECT_FALSE(threw_from_the_call);
    ASSERT_TRUE(pending.has_value());

    bool threw_from_the_await = false;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            (void)co_await std::move(*pending);
        } catch (const std::exception&) {
            threw_from_the_await = true;
        }
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(threw_from_the_await);
    EXPECT_TRUE(server.targets().empty());
    EXPECT_TRUE(requested_scopes.empty());
}

// Constructing a scope dereferences the client, so a null one is refused in the constructor, as the
// sibling constructor refuses it, instead of faulting.
TEST(AuthAuthenticatorConstructionTest, RefusesANullHttpClientInsteadOfFaulting) {
    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthConfig config;
    config.client_id = "test-client";

    EXPECT_THROW(mcp::auth::OAuthAuthenticator(store, nullptr, config, "http://server1"),
                 std::invalid_argument);
}

// The same property on OAuthAuthenticator. If close() were stateless there -- merely forwarding to
// OAuthHttpClient::abort_pending() and letting a request started afterward run -- then
// try_refresh_token() after close() would perform a real token-refresh exchange and overwrite the
// stored token. The sticky `aborted` flag on OAuthHttpClient closes this too: the refresh's own POST
// never opens a connection, run_refresh() folds that failure into its existing `false` return, and
// the stale token is left exactly as it was.
TEST(AuthTransportCloseTest, AuthenticatorCloseThenRefreshPerformsNoNetworkIO) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    int token_requests = 0;
    server.set_handler([&](const http::request<http::string_body>&) {
        ++token_requests;
        return json_response(token_document());
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::TokenResponse stored;
    stored.access_token = "stale-access-token";
    stored.token_type = "Bearer";
    stored.refresh_token = "stale-refresh-token";
    store->store(base + "/mcp", stored);

    mcp::auth::OAuthConfig config;
    config.client_id = "test-client";
    config.token_endpoint = base + "/token";
    config.redirect_uri = "http://127.0.0.1:9999/callback";

    auto http_client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    http_client->set_metadata_policy(loopback_policy(server.origin()));
    auto authenticator =
        std::make_shared<mcp::auth::OAuthAuthenticator>(store, http_client, config, base + "/mcp");

    bool refreshed = true;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        authenticator->close();
        refreshed = co_await authenticator->try_refresh_token();
        server.close();
    });

    io_ctx.run();

    EXPECT_FALSE(refreshed);
    EXPECT_EQ(token_requests, 0);
    EXPECT_TRUE(server.targets().empty());
    // The stale token was left alone, not overwritten by a refresh that should never have run.
    EXPECT_EQ(authenticator->get_access_token(), "stale-access-token");
}

// The live guard for scope-latch lifetime, and the one to edit if you change how scopes are held.
//
// Counts the abort latches alive in the process, drives a churn of authenticators that each run a
// real token refresh through their scope, and requires the count to return to its starting value. The
// peak assertion keeps the test from passing vacuously against instrumentation that always reports
// zero; the peak is the number of authenticators the test is holding.
TEST(AuthHttpClientScopeRetentionTest, TheScopeAbortLatchIsReleasedByEveryChurnedAuthenticator) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    constexpr int churn = 16;

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    auto http_client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    http_client->set_metadata_policy(loopback_policy(server.origin()));

    const auto baseline = mcp::auth::internal::live_scope_latch_count();
    std::size_t peak = baseline;
    int in_flight_samples = 0;
    int refreshed = 0;

    // Single-threaded io_context: the handler runs on the same thread as the churn coroutine, so
    // these are plain variables rather than atomics.
    server.set_handler([&](const http::request<http::string_body>&) {
        ++in_flight_samples;
        peak = std::max(peak, mcp::auth::internal::live_scope_latch_count());
        return json_response(token_document());
    });
    mcp_test::spawn_detached(io_ctx, server.serve(churn));

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        // Held together on purpose: the peak has to exceed the baseline by more than one, so a
        // counter that merely toggled would not satisfy it.
        std::vector<std::shared_ptr<mcp::auth::OAuthAuthenticator>> live;
        for (int index = 0; index < churn; ++index) {
            const auto server_url = base + "/server" + std::to_string(index);
            mcp::auth::TokenResponse stored;
            stored.access_token = "stale-access-token";
            stored.token_type = "Bearer";
            stored.refresh_token = "stale-refresh-token";
            store->store(server_url, stored);

            mcp::auth::OAuthConfig config;
            config.client_id = "churn-client";
            config.token_endpoint = base + "/token";
            config.redirect_uri = "http://127.0.0.1:9999/callback";

            auto authenticator =
                std::make_shared<mcp::auth::OAuthAuthenticator>(store, http_client, config, server_url);
            // A real exchange through the scope: the token server's handler runs inside this
            // co_await, and that is where the peak is sampled.
            if (co_await authenticator->try_refresh_token()) {
                ++refreshed;
            }
            authenticator->close();
            live.push_back(std::move(authenticator));
        }
        // Every scope goes away here; nothing the test holds references a latch afterward.
        live.clear();
        server.close();
    });

    io_ctx.run();

    ASSERT_EQ(refreshed, churn) << "the churn did not actually perform its exchanges";
    ASSERT_EQ(in_flight_samples, churn)
        << "the peak was never sampled with an exchange in flight, so it reports the count at some "
           "other moment and the comment above is describing something the test does not measure";
    EXPECT_GT(peak, baseline + 1)
        << "latches were never counted, so returning to the baseline proves nothing";
    EXPECT_EQ(mcp::auth::internal::live_scope_latch_count(), baseline)
        << "a scope's abort latch outlived the authenticator that owned it";
}

// OAuthAuthenticator takes its client by shared_ptr, so one client may be shared across several
// servers and close() must end only that authenticator's own scope. Latching the whole client would
// disable every other holder silently: run_refresh() reports a failed refresh as a plain `false`,
// so the survivor raises nothing and its tokens stop renewing.
TEST(AuthTransportCloseTest, ClosingOneAuthenticatorLeavesAnotherSharingTheSameClientWorking) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    std::vector<std::string> token_targets;
    server.set_handler([&](const http::request<http::string_body>& request) {
        token_targets.emplace_back(request.target());
        return json_response(token_document());
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    const auto closed_server = base + "/closed-server";
    const auto surviving_server = base + "/surviving-server";
    for (const auto& server_url : {closed_server, surviving_server}) {
        mcp::auth::TokenResponse stored;
        stored.access_token = "stale-access-token";
        stored.token_type = "Bearer";
        stored.refresh_token = "stale-refresh-token";
        store->store(server_url, stored);
    }

    // One client, shared.
    auto http_client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    http_client->set_metadata_policy(loopback_policy(server.origin()));

    mcp::auth::OAuthConfig closed_config;
    closed_config.client_id = "closed-client";
    closed_config.token_endpoint = base + "/closed-token";
    closed_config.redirect_uri = "http://127.0.0.1:9999/callback";

    mcp::auth::OAuthConfig surviving_config;
    surviving_config.client_id = "surviving-client";
    surviving_config.token_endpoint = base + "/surviving-token";
    surviving_config.redirect_uri = "http://127.0.0.1:9999/callback";

    auto closing = std::make_shared<mcp::auth::OAuthAuthenticator>(store, http_client, closed_config,
                                                                   closed_server);
    auto surviving = std::make_shared<mcp::auth::OAuthAuthenticator>(
        store, http_client, surviving_config, surviving_server);

    bool closed_refreshed = true;
    bool surviving_refreshed = false;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        closing->close();
        // The closed one is still closed: its own refresh must not reach the network.
        closed_refreshed = co_await closing->try_refresh_token();
        // The one nobody closed must be entirely unaffected.
        surviving_refreshed = co_await surviving->try_refresh_token();
        server.close();
    });

    io_ctx.run();

    EXPECT_FALSE(closed_refreshed);
    EXPECT_TRUE(surviving_refreshed)
        << "closing one authenticator disabled another that only shares the client";
    // Exactly one token request, from the surviving authenticator, at its own endpoint.
    const std::vector<std::string> expected_targets{"/surviving-token"};
    EXPECT_EQ(token_targets, expected_targets);
    EXPECT_EQ(closing->get_access_token(), "stale-access-token");
    EXPECT_EQ(surviving->get_access_token(), "granted-access-token");
}

// close() must be safe to call more than once (OAuthClientTransport::close() itself is idempotent
// and calls it only once per transport, but the manager and authenticator are reachable directly),
// and a write issued after close() must fail fast rather than hang or reach the network.
TEST(AuthTransportCloseTest, CloseTwiceIsIdempotentAndARequestAfterCloseFailsFast) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler([&base](const http::request<http::string_body>&) {
        http::response<http::string_body> challenge{http::status::unauthorized, 11};
        challenge.set(http::field::www_authenticate,
                      R"(Bearer resource_metadata=")" + base + R"(/prm")");
        return challenge;
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
    auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(inner, manager);

    bool completed = false;
    std::exception_ptr failure;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        transport->close();
        transport->close();  // Must not throw, hang, or double-release anything.
        try {
            co_await transport->write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (...) {
            failure = std::current_exception();
        }
        completed = true;
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(completed);
    EXPECT_NE(failure, nullptr);
    EXPECT_TRUE(server.targets().empty());
}

TEST(AuthTransportCloseTest, CloseWithQueuedPendingRequestsFailsThemPromptlyWithoutHanging) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    LoopbackServer resource_server(io_ctx);
    const auto resource_base = resource_server.base_url();
    resource_server.set_handler([&](const http::request<http::string_body>&) {
        http::response<http::string_body> challenge{http::status::unauthorized, 11};
        challenge.set(http::field::www_authenticate,
                      R"(Bearer resource_metadata=")" + stalling_base + R"(/prm")");
        return challenge;
    });
    mcp_test::spawn_detached(io_ctx, resource_server.serve(10));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = resource_base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins = {resource_base, stalling_base};
    policy.allow_plain_http_loopback = true;
    config.policy = policy;

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
    auto inner =
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), resource_base + "/mcp");
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(inner, manager);

    constexpr int request_count = 3;
    std::vector<std::string> wires;
    for (int index = 0; index < request_count; ++index) {
        wires.push_back(json{{"jsonrpc", "2.0"}, {"id", index}, {"method", "tools/call"}}.dump());
    }

    int completed = 0;
    int failed = 0;
    bool timed_out = false;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && completed < request_count) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    for (const auto& wire : wires) {
        mcp_test::spawn_detached(
            io_ctx, [&transport, &failed, &completed, &watchdog, wire]() -> mcp::Task<void> {
                try {
                    co_await transport->write_message(wire);
                } catch (...) {
                    ++failed;
                }
                ++completed;
                if (completed == request_count) {
                    watchdog.cancel();
                }
            });
    }

    asio::steady_timer closer(io_ctx);
    closer.expires_after(std::chrono::milliseconds(200));
    closer.async_wait([&](boost::system::error_code) {
        transport->close();
        resource_server.close();
    });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: close() left a queued request parked";
    EXPECT_EQ(completed, request_count);
    EXPECT_EQ(failed, request_count);
}

// OAuthClientTransport::close() ends the authorization attempt the transport has in flight, but
// the manager it was built on belongs to the application, and a reconnect builds a new transport
// over the same one. If closing the transport closed the manager, every later challenge on it
// would fail with "OAuth authorization manager closed" and the reconnect could never authorize.
TEST(AuthTransportCloseTest, ANewTransportOverTheSameManagerAuthorizesAfterTheFirstIsClosed) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    // The first transport's challenge names metadata on the stalling server, so its attempt is
    // still in flight when it is closed. Every later challenge names this server's own metadata.
    bool stall_discovery = true;
    int authorized_calls = 0;
    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            if (request[http::field::authorization] == "Bearer granted-access-token") {
                ++authorized_calls;
                return status_response(http::status::accepted);
            }
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            const auto& metadata_base = stall_discovery ? stalling_base : base;
            challenge.set(http::field::www_authenticate,
                          R"(Bearer resource_metadata=")" + metadata_base + R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(20));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    mcp::auth::MetadataFetchPolicy policy;
    policy.allowed_origins = {base, stalling_base};
    policy.allow_plain_http_loopback = true;
    config.policy = policy;

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
    auto first = std::make_shared<mcp::auth::OAuthClientTransport>(
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp"), manager);

    const std::string wire = R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})";
    bool first_failed = false;
    bool done = false;
    bool timed_out = false;
    std::string second_failure;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !done) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            co_await first->write_message(wire);
        } catch (...) {
            first_failed = true;
        }
        // The reconnect: a new transport over the same manager.
        stall_discovery = false;
        auto second = std::make_shared<mcp::auth::OAuthClientTransport>(
            std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp"), manager);
        try {
            co_await second->write_message(wire);
        } catch (const std::exception& error) {
            second_failure = error.what();
        }
        second->close();
        done = true;
        watchdog.cancel();
        server.close();
    });

    asio::steady_timer closer(io_ctx);
    closer.expires_after(std::chrono::milliseconds(200));
    closer.async_wait([&](boost::system::error_code) { first->close(); });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: the closed transport or its reconnect never finished";
    EXPECT_TRUE(first_failed);
    EXPECT_GE(stalling.accepted(), 1);
    EXPECT_TRUE(second_failure.empty()) << second_failure;
    EXPECT_EQ(authorized_calls, 1);
    // Only the reconnect reached the consent step; the first attempt was still in discovery.
    EXPECT_EQ(requested_scopes.size(), 1U);
    EXPECT_EQ(manager->get_access_token(), "granted-access-token");
}

// The same holds for an OAuthAuthenticator: closing a transport built on it leaves it able to
// refresh for the next transport.
TEST(AuthTransportCloseTest, ClosingATransportLeavesItsAuthenticatorRefreshing) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    int token_requests = 0;
    server.set_handler([&](const http::request<http::string_body>&) {
        ++token_requests;
        return json_response(token_document());
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::TokenResponse stored;
    stored.access_token = "stale-access-token";
    stored.token_type = "Bearer";
    stored.refresh_token = "stale-refresh-token";
    store->store(base + "/mcp", stored);

    mcp::auth::OAuthConfig config;
    config.client_id = "test-client";
    config.token_endpoint = base + "/token";
    config.redirect_uri = "http://127.0.0.1:9999/callback";

    auto http_client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    http_client->set_metadata_policy(loopback_policy(server.origin()));
    auto authenticator =
        std::make_shared<mcp::auth::OAuthAuthenticator>(store, http_client, config, base + "/mcp");
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp"),
        authenticator);

    bool refreshed = false;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        transport->close();
        refreshed = co_await authenticator->try_refresh_token();
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(refreshed);
    EXPECT_EQ(token_requests, 1);
    EXPECT_EQ(authenticator->get_access_token(), "granted-access-token");
}

// What a transport's close() does end is the authenticator's refresh already in flight. The next
// refresh goes out on the network again rather than being refused.
TEST(AuthTransportCloseTest, ClosingATransportEndsOnlyTheAuthenticatorsRefreshInFlight) {
    asio::io_context io_ctx;
    StallingServer stalling(io_ctx);
    stalling.accept_and_stall();
    const auto stalling_base = stalling.base_url();

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::TokenResponse stored;
    stored.access_token = "stale-access-token";
    stored.token_type = "Bearer";
    stored.refresh_token = "stale-refresh-token";
    store->store(stalling_base + "/mcp", stored);

    mcp::auth::OAuthConfig config;
    config.client_id = "test-client";
    config.token_endpoint = stalling_base + "/token";
    config.redirect_uri = "http://127.0.0.1:9999/callback";

    auto http_client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    http_client->set_metadata_policy(loopback_policy(stalling_base));
    auto authenticator = std::make_shared<mcp::auth::OAuthAuthenticator>(store, http_client, config,
                                                                         stalling_base + "/mcp");
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), stalling_base + "/mcp"),
        authenticator);

    bool first_refreshed = true;
    bool second_refreshed = true;
    bool done = false;
    bool timed_out = false;
    int accepted_before_authenticator_close = 0;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !done) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        first_refreshed = co_await authenticator->try_refresh_token();
        stalling.accept_and_stall();
        second_refreshed = co_await authenticator->try_refresh_token();
        done = true;
        watchdog.cancel();
        stalling.close();
    });

    // The first refresh is parked on the stalled token endpoint when the transport closes. The
    // second has reached the endpoint by the time the authenticator itself is closed, which is what
    // ends it.
    asio::steady_timer closer(io_ctx);
    closer.expires_after(std::chrono::milliseconds(200));
    closer.async_wait([&](boost::system::error_code) { transport->close(); });
    asio::steady_timer authenticator_closer(io_ctx);
    authenticator_closer.expires_after(std::chrono::milliseconds(600));
    authenticator_closer.async_wait([&](boost::system::error_code) {
        accepted_before_authenticator_close = stalling.accepted();
        authenticator->close();
    });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: a close() left a refresh parked on the stalled endpoint";
    EXPECT_FALSE(first_refreshed);
    EXPECT_FALSE(second_refreshed);
    EXPECT_EQ(accepted_before_authenticator_close, 2)
        << "the refresh after the transport closed was refused instead of reaching the network";
    EXPECT_EQ(authenticator->get_access_token(), "stale-access-token");
}

namespace {

/// Authorize `manager` against `server`, whose handler must answer the protected-resource metadata,
/// authorization server metadata and token requests.
mcp::Task<bool> authorize_against(mcp::auth::OAuthAuthorizationManager& manager,
                                  const std::string& base) {
    co_return co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                    R"(/prm")");
}

/// Answers metadata and every token request, counting refresh grants among them.
LoopbackServer::Handler refresh_counting_handler(const std::string& base, int* refresh_grants) {
    return [base, refresh_grants](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            if (request.body().find("grant_type=refresh_token") != std::string::npos) {
                ++*refresh_grants;
                return json_response({{"access_token", "renewed-access-token"},
                                      {"token_type", "Bearer"},
                                      {"refresh_token", "renewed-refresh-token"},
                                      {"expires_in", 3600}});
            }
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    };
}

}  // namespace

// A refresh token may be rotated on every use. A second exchange of the same one then presents an
// invalidated token, and the authorization server answers that by revoking the active refresh
// token too (RFC 9700 section 4.14.2). So refreshes that overlap share one exchange and all report
// its outcome.
TEST(AuthAuthorizationManagerTest, ConcurrentRefreshesShareOneRefreshGrant) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    int refresh_grants = 0;
    server.set_handler(refresh_counting_handler(base, &refresh_grants));
    mcp_test::spawn_detached(io_ctx, server.serve(10));

    ManagerFixture fixture;
    fixture.config.server_url = base + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server.origin());
    mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store, fixture.config,
                                                 echoing_callback(nullptr));

    constexpr int refreshers = 3;
    bool authorized = false;
    int refreshed = 0;
    int completed = 0;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        authorized = co_await authorize_against(manager, base);
        for (int index = 0; index < refreshers; ++index) {
            mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
                if (co_await manager.try_refresh_token()) {
                    ++refreshed;
                }
                if (++completed == refreshers) {
                    server.close();
                }
            });
        }
    });

    io_ctx.run();

    ASSERT_TRUE(authorized);
    EXPECT_EQ(completed, refreshers);
    EXPECT_EQ(refreshed, refreshers);
    EXPECT_EQ(refresh_grants, 1);
    EXPECT_EQ(manager.get_access_token(), "renewed-access-token");
}

// Cancelling releases a refresh in flight and the refreshes waiting on it, and the next refresh
// starts a new exchange on a fresh client.
TEST(AuthAuthorizationManagerTest, CancelReleasesARefreshInFlightAndLeavesRefreshWorking) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    int refresh_grants = 0;
    server.set_handler(refresh_counting_handler(base, &refresh_grants));
    // Three requests authorize. The server then stops reading, so the next refresh connects (the
    // listen backlog accepts it) and waits for a response that never comes.
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    ManagerFixture fixture;
    fixture.config.server_url = base + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server.origin());
    mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store, fixture.config,
                                                 echoing_callback(nullptr));

    bool authorized = false;
    int released = 0;
    int refreshed_while_stalled = 0;
    bool refreshed_after_cancel = false;
    bool done = false;
    bool timed_out = false;
    bool stopping = false;

    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !done) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    const auto stalled_refresh = [&]() -> mcp::Task<void> {
        if (co_await manager.try_refresh_token()) {
            ++refreshed_while_stalled;
        }
        ++released;
    };

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        authorized = co_await authorize_against(manager, base);
        mcp_test::spawn_detached(io_ctx, stalled_refresh());
        mcp_test::spawn_detached(io_ctx, stalled_refresh());
    });

    asio::steady_timer canceller(io_ctx);
    canceller.expires_after(std::chrono::milliseconds(300));
    canceller.async_wait([&](boost::system::error_code) {
        manager.cancel_pending();
        // Serve again, one connection at a time until told to stop. The aborted refresh's
        // connection is still queued in the backlog and comes first; whether its request can still
        // be read or not, the loop moves on to the next connection.
        mcp_test::spawn_detached(io_ctx, [&]() -> asio::awaitable<void> {
            while (!stopping) {
                co_await server.serve(1);
            }
        });
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            refreshed_after_cancel = co_await manager.try_refresh_token();
            done = true;
            watchdog.cancel();
            stopping = true;
            server.close();
        });
    });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: cancel_pending() left a refresh parked";
    ASSERT_TRUE(authorized);
    EXPECT_EQ(released, 2);
    EXPECT_EQ(refreshed_while_stalled, 0);
    EXPECT_TRUE(refreshed_after_cancel);
    EXPECT_GE(refresh_grants, 1);
    EXPECT_EQ(manager.get_access_token(), "renewed-access-token");
}

namespace {

/// Token store whose load() on one chosen thread reads the token and then parks until released,
/// like a file or keychain store whose reader is descheduled mid-call.
class ParkingTokenStore final : public mcp::auth::TokenStore {
   public:
    void store(const std::string& server_url, mcp::auth::TokenResponse token) override {
        inner_.store(server_url, std::move(token));
    }
    [[nodiscard]] std::optional<mcp::auth::TokenResponse> load(
        const std::string& server_url) const override {
        auto token = inner_.load(server_url);
        if (park_thread_.load() == std::this_thread::get_id()) {
            mark_started();
            released_.wait();
        }
        return token;
    }
    void remove(const std::string& server_url) override { inner_.remove(server_url); }

    void park_loads_on_this_thread() { park_thread_ = std::this_thread::get_id(); }
    /// Signals that the parked thread's refresh call has begun: from load() when the call reads
    /// the store, or by the caller once the call returns without having read it.
    void mark_started() const {
        std::call_once(started_once_, [this] { started_.set_value(); });
    }
    void wait_started() const { started_.get_future().wait(); }
    void release() { release_.set_value(); }

   private:
    mcp::auth::InMemoryTokenStore inner_;
    std::atomic<std::thread::id> park_thread_{};
    mutable std::once_flag started_once_;
    mutable std::promise<void> started_;
    std::promise<void> release_;
    std::shared_future<void> released_{release_.get_future().share()};
};

}  // namespace

// A refresh whose call began before another refresh finished still must not present the refresh
// token that the other one rotated. The token is read by whichever refresh leads the exchange,
// once it leads it, not when the call begins.
TEST(AuthAuthorizationManagerTest, ARefreshThatBeganEarlierDoesNotPresentARotatedRefreshToken) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    int refresh_grants = 0;
    server.set_handler(refresh_counting_handler(base, &refresh_grants));
    mcp_test::spawn_detached(io_ctx, server.serve(10));

    auto store = std::make_shared<ParkingTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());
    mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                 echoing_callback(nullptr));

    std::thread second;
    bool authorized = false;
    bool first_refreshed = false;
    bool second_refreshed = false;
    int completed = 0;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        authorized = co_await authorize_against(manager, base);
        second = std::thread([&] {
            store->park_loads_on_this_thread();
            auto refresh = manager.try_refresh_token();
            store->mark_started();
            mcp_test::spawn_detached(io_ctx,
                                     [&, refresh = std::move(refresh)]() mutable -> mcp::Task<void> {
                                         second_refreshed = co_await std::move(refresh);
                                         if (++completed == 2) {
                                             server.close();
                                         }
                                     });
        });
        store->wait_started();
        first_refreshed = co_await manager.try_refresh_token();
        store->release();
        if (++completed == 2) {
            server.close();
        }
    });

    io_ctx.run();
    second.join();

    ASSERT_TRUE(authorized);
    EXPECT_TRUE(first_refreshed);
    EXPECT_TRUE(second_refreshed);
    EXPECT_EQ(refresh_grants, 1);
    const auto original_presented =
        std::count_if(server.bodies().begin(), server.bodies().end(), [](const std::string& body) {
            return body.find("grant_type=refresh_token") != std::string::npos &&
                   body.find("refresh_token=granted-refresh-token") != std::string::npos;
        });
    EXPECT_EQ(original_presented, 1) << "the original refresh token was presented more than once";
}

// A challenge cancelled before it reaches the consent callback must not ask for consent, and its
// failure says it was cancelled.
TEST(AuthAuthorizationManagerTest, ACancelledChallengeDoesNotAskForConsent) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    int refresh_grants = 0;
    server.set_handler(refresh_counting_handler(base, &refresh_grants));
    mcp_test::spawn_detached(io_ctx, server.serve(10));

    ManagerFixture fixture;
    fixture.config.server_url = base + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server.origin());
    int consent_prompts = 0;
    auto echo = echoing_callback(nullptr);
    mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store, fixture.config,
                                                 [&](const mcp::auth::AuthorizationRequest& request) {
                                                     ++consent_prompts;
                                                     return echo(request);
                                                 });

    bool authorized = false;
    bool cancelled_result = false;
    std::string cancelled_error;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        authorized = co_await authorize_against(manager, base);
        auto cancelled = manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                      R"(/prm", scope="step-up")");
        manager.cancel_pending();
        try {
            cancelled_result = co_await std::move(cancelled);
        } catch (const std::exception& error) {
            cancelled_error = error.what();
        }
        server.close();
    });

    io_ctx.run();

    ASSERT_TRUE(authorized);
    EXPECT_FALSE(cancelled_result);
    EXPECT_EQ(cancelled_error, "OAuth authorization attempt was cancelled");
    EXPECT_EQ(consent_prompts, 1);
    const auto last = manager.last_authorization_request();
    ASSERT_TRUE(last.has_value());
    EXPECT_FALSE(last->scope.has_value()) << "the cancelled attempt replaced the recorded request";
}

namespace {

/// Closes the transport while its write's refresh is on the wire, then answers that refresh with
/// `refresh_refused` deciding between a new grant and invalid_grant. The write must fail without
/// starting a new authorization.
void expect_close_during_refresh_starts_no_authorization(bool refresh_refused) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    std::shared_ptr<mcp::auth::OAuthClientTransport> transport;
    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer resource_metadata=")" + base + R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            if (request.body().find("grant_type=refresh_token") != std::string::npos) {
                transport->close();
                if (refresh_refused) {
                    http::response<http::string_body> refused{http::status::bad_request, 11};
                    refused.set(http::field::content_type, "application/json");
                    refused.body() = R"({"error":"invalid_grant"})";
                    return refused;
                }
                return json_response({{"access_token", "renewed-access-token"},
                                      {"token_type", "Bearer"},
                                      {"refresh_token", "renewed-refresh-token"},
                                      {"expires_in", 3600}});
            }
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(20));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());
    int consent_prompts = 0;
    auto echo = echoing_callback(nullptr);
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
        [&](const mcp::auth::AuthorizationRequest& request) {
            ++consent_prompts;
            return echo(request);
        });
    transport = std::make_shared<mcp::auth::OAuthClientTransport>(
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp"), manager);

    bool authorized = false;
    std::string write_failure;
    bool done = false;
    bool timed_out = false;
    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !done) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        authorized = co_await authorize_against(*manager, base);
        try {
            co_await transport->write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (const std::exception& error) {
            write_failure = error.what();
        }
        done = true;
        watchdog.cancel();
        server.close();
    });

    io_ctx.run();

    ASSERT_FALSE(timed_out) << "watchdog: the write outlived its transport's close()";
    ASSERT_TRUE(authorized);
    EXPECT_FALSE(write_failure.empty());
    EXPECT_EQ(consent_prompts, 1) << "the closed transport's write asked for consent again";
    // Authorizing takes three requests; the write adds its 401 and the refresh, and nothing after.
    EXPECT_EQ(server.targets().size(), 5U);
}

}  // namespace

// close() cancels the refresh a write is waiting on. The write then has no transport left to retry
// on, so it fails instead of falling through to a new interactive authorization.
TEST(AuthTransportCloseTest, ClosingDuringAWritesRefreshStartsNoNewAuthorization) {
    expect_close_during_refresh_starts_no_authorization(false);
}

TEST(AuthTransportCloseTest, ClosingDuringAWritesRefusedRefreshStartsNoNewAuthorization) {
    expect_close_during_refresh_starts_no_authorization(true);
}

namespace {

/// Forwards to a manager, but closes the transport just before forwarding a challenge: a close()
/// from another thread that lands after the write's own check and before the manager has
/// registered the attempt, so close() finds nothing to cancel. With `forwards_cancel` false it
/// keeps the default no-op cancel_pending(), as a wrapper that does not override it does.
class CloseBeforeChallengeAuthenticator final : public mcp::auth::Authenticator {
   public:
    CloseBeforeChallengeAuthenticator(std::shared_ptr<mcp::auth::OAuthAuthorizationManager> manager,
                                      bool forwards_cancel)
        : manager_(std::move(manager)), forwards_cancel_(forwards_cancel) {}

    [[nodiscard]] std::string get_access_token() const override { return manager_->get_access_token(); }
    mcp::Task<bool> try_refresh_token() override { return manager_->try_refresh_token(); }
    mcp::Task<bool> try_handle_challenge(const std::string& www_authenticate) override {
        if (const auto closing = transport.lock()) {
            closing->close();
        }
        return manager_->try_handle_challenge(www_authenticate);
    }
    void cancel_pending() override {
        if (forwards_cancel_) {
            manager_->cancel_pending();
        }
    }

    std::weak_ptr<mcp::auth::OAuthClientTransport> transport;

   private:
    std::shared_ptr<mcp::auth::OAuthAuthorizationManager> manager_;
    bool forwards_cancel_;
};

/// Writes through a transport that closes as the write hands a challenge to the authenticator, then
/// authorizes the manager directly. The write fails as closed either way, and the manager must be
/// left ready for the next caller. Returns how many consent prompts the write itself caused.
int consent_prompts_for_a_write_whose_transport_closes(bool forwards_cancel) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    int refresh_grants = 0;
    const auto metadata_and_tokens = refresh_counting_handler(base, &refresh_grants);
    server.set_handler([&](const http::request<http::string_body>& request) {
        if (request.target() == "/mcp") {
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer resource_metadata=")" + base + R"(/prm")");
            return challenge;
        }
        return metadata_and_tokens(request);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(20));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());
    int consent_prompts = 0;
    auto echo = echoing_callback(nullptr);
    auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
        io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
        [&](const mcp::auth::AuthorizationRequest& request) {
            ++consent_prompts;
            return echo(request);
        });
    auto authenticator = std::make_shared<CloseBeforeChallengeAuthenticator>(manager, forwards_cancel);
    auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(
        std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp"),
        authenticator);
    authenticator->transport = transport;

    std::string write_failure;
    int prompts_for_the_write = -1;
    bool authorized_afterwards = false;
    bool done = false;
    bool timed_out = false;
    asio::steady_timer watchdog(io_ctx);
    watchdog.expires_after(g_hang_guard);
    watchdog.async_wait([&](boost::system::error_code error) {
        if (!error && !done) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        try {
            co_await transport->write_message(R"({"jsonrpc":"2.0","id":1,"method":"tools/call"})");
        } catch (const std::exception& error) {
            write_failure = error.what();
        }
        prompts_for_the_write = consent_prompts;
        authorized_afterwards = co_await authorize_against(*manager, base);
        done = true;
        watchdog.cancel();
        server.close();
    });

    io_ctx.run();

    EXPECT_FALSE(timed_out) << "watchdog: the attempt the write started left the manager's flight "
                               "parked";
    EXPECT_EQ(write_failure, "OAuthClientTransport is closed");
    EXPECT_TRUE(authorized_afterwards);
    EXPECT_EQ(consent_prompts, prompts_for_the_write + 1);
    return prompts_for_the_write;
}

}  // namespace

// A write whose transport closes just as it hands a challenge to the authenticator cancels the
// attempt it started, so nobody is asked for consent on behalf of a closed transport.
TEST(AuthTransportCloseTest, AWriteCancelsTheAuthorizationItStartsAsItsTransportCloses) {
    EXPECT_EQ(consent_prompts_for_a_write_whose_transport_closes(true), 0);
}

// An authenticator whose cancel_pending() does nothing cannot have that attempt cancelled. The
// write still waits for it instead of abandoning it, because the manager's flight is cleared only
// when the attempt finishes, and an abandoned one would leave every later challenge waiting on it.
TEST(AuthTransportCloseTest, AWriteWaitsForAnAttemptItsAuthenticatorCannotCancel) {
    EXPECT_EQ(consent_prompts_for_a_write_whose_transport_closes(false), 1);
}

TEST(AuthIssuerBindingTest, RejectsAuthServerMetadataWhoseIssuerIsNotItsDiscoveryLocation) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            http::response<http::string_body> challenge{http::status::unauthorized, 11};
            challenge.set(http::field::www_authenticate,
                          R"(Bearer resource_metadata=")" + base + R"(/prm")");
            return challenge;
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            // The document claims to be a different authorization server than the one it was
            // fetched from -- RFC 8414 3.3 makes that a hard refusal, not a normalization problem.
            auto metadata = auth_server_metadata(base, true);
            metadata["issuer"] = "https://other.example.com";
            return json_response(metadata);
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(5));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    std::vector<std::string> requested_scopes;
    bool threw = false;

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
            io_ctx.get_executor(), store, config, recording_callback(&requested_scopes));
        try {
            (void)co_await manager->try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                         R"(/prm")");
        } catch (const std::exception&) {
            threw = true;
        }
        server.close();
    });

    io_ctx.run();

    EXPECT_TRUE(threw);
    // Refused before any consent prompt or token exchange could bind a credential to the wrong AS.
    EXPECT_TRUE(requested_scopes.empty());
    EXPECT_FALSE(store->load(config.server_url).has_value());
}

namespace {

/// Runs one challenge against a server whose metadata names `authorization_endpoint`, and reports
/// whether the challenge threw and which authorization URL reached the consent callback.
struct EndpointOutcome {
    bool threw{false};
    std::string authorization_url;
    std::size_t requests{0};
};

EndpointOutcome challenge_with_authorization_endpoint(const std::string& authorization_endpoint) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            auto metadata = auth_server_metadata(base, true);
            metadata["authorization_endpoint"] = authorization_endpoint;
            return json_response(metadata);
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    EndpointOutcome outcome;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
            io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
            echoing_callback(&outcome.authorization_url));
        try {
            (void)co_await manager->try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                         R"(/prm")");
        } catch (const std::exception&) {
            outcome.threw = true;
        }
        server.close();
    });
    io_ctx.run();
    outcome.requests = server.targets().size();
    return outcome;
}

}  // namespace

// The application opens the authorization URL in a browser, and the server names it. A URL of
// another scheme, with a fragment, or with characters a URI cannot hold never reaches the callback.
TEST(AuthAuthorizationEndpointTest, RefusesAnEndpointThatIsNotAPlainHttpsUrl) {
    const std::vector<std::string> endpoints = {
        "file:///etc/passwd",
        "javascript:alert(document.cookie)//",
        R"(\\attacker.test\share\payload.exe)",
        R"(https://x.test/a";touch${IFS}/tmp/pwned;")",
        "https://x.test/a b",
        "https://x.test/authorize#fragment",
        "http://x.test/authorize",
        "data:text/html,hello",
    };
    for (const auto& endpoint : endpoints) {
        const auto outcome = challenge_with_authorization_endpoint(endpoint);
        EXPECT_TRUE(outcome.threw) << endpoint;
        EXPECT_TRUE(outcome.authorization_url.empty())
            << endpoint << " -> " << outcome.authorization_url;
        // Refused after the two metadata documents and before any token request.
        EXPECT_EQ(outcome.requests, 2U) << endpoint;
    }
}

// The browser, not the SDK, connects to the authorization endpoint, so it may sit on another origin
// than the metadata, as many providers' do.
TEST(AuthAuthorizationEndpointTest, AcceptsAnHttpsEndpointOnAnotherOrigin) {
    const auto outcome = challenge_with_authorization_endpoint("https://login.example.com/authorize");
    EXPECT_FALSE(outcome.threw);
    EXPECT_EQ(outcome.authorization_url.rfind("https://login.example.com/authorize?", 0), 0U)
        << outcome.authorization_url;
    EXPECT_EQ(outcome.requests, 3U);
}

TEST(AuthClientIdentityBindingTest, RefusesInjectedCredentialsBoundToADifferentIssuer) {
    mcp::auth::ClientIdentityConfig config;
    mcp::auth::OAuthClientInformation injected;
    injected.client_id = "client-for-as-one";
    injected.client_secret = "secret-for-as-one";
    injected.issuer = "https://as-one.example.com";
    config.pre_registered = injected;

    mcp::auth::ClientIdentityServerFacts other;
    other.issuer = "https://as-two.example.com";
    // A registration endpoint is on offer, and it must still not be taken: injected credentials are
    // terminal, so a misbound secret yields no identity rather than a silent dynamic registration.
    other.registration_endpoint = "https://as-two.example.com/register";

    EXPECT_EQ(mcp::auth::select_client_identity(config, other, std::nullopt),
              mcp::auth::ClientIdentityDecision::eUnavailable);

    mcp::auth::ClientIdentityServerFacts matching;
    matching.issuer = "https://as-one.example.com";
    EXPECT_EQ(mcp::auth::select_client_identity(config, matching, std::nullopt),
              mcp::auth::ClientIdentityDecision::eUsePreRegistered);

    // Credentials that never named an issuer are unbound, not universally bound. A secret that
    // belongs to nobody in particular must not be handed to whichever authorization server the
    // protected-resource document happened to name.
    config.pre_registered->issuer.clear();
    EXPECT_EQ(mcp::auth::select_client_identity(config, other, std::nullopt),
              mcp::auth::ClientIdentityDecision::eUnavailable);
    EXPECT_EQ(mcp::auth::select_client_identity(config, matching, std::nullopt),
              mcp::auth::ClientIdentityDecision::eUnavailable);
}

// The refusal is aimed at the secret, not at injected credentials in general. A public client's
// `client_id` is not confidential, so an unbound one still authorizes normally.
TEST(AuthClientIdentityBindingTest, UnboundPublicClientCredentialsAreStillUsed) {
    mcp::auth::ClientIdentityConfig config;
    mcp::auth::OAuthClientInformation injected;
    injected.client_id = "public-client";
    config.pre_registered = injected;

    mcp::auth::ClientIdentityServerFacts anywhere;
    anywhere.issuer = "https://as-two.example.com";
    anywhere.registration_endpoint = "https://as-two.example.com/register";

    EXPECT_EQ(mcp::auth::select_client_identity(config, anywhere, std::nullopt),
              mcp::auth::ClientIdentityDecision::eUsePreRegistered);

    // An empty-string secret is no secret at all and must not trip the refusal.
    config.pre_registered->client_secret = "";
    EXPECT_EQ(mcp::auth::select_client_identity(config, anywhere, std::nullopt),
              mcp::auth::ClientIdentityDecision::eUsePreRegistered);
}

namespace {

/// What an end-to-end run of the shorthand `client_id` / `client_secret` / `client_issuer` config
/// did, seen from the authorization server's side of the wire.
struct InjectedSecretOutcome {
    bool authorized{false};
    std::string failure;
    std::vector<std::string> targets;
    bool secret_seen_on_the_wire{false};
};

/// Drive one challenge with shorthand credentials whose bound issuer is `choose_issuer(base)`,
/// against a loopback authorization server that advertises `client_secret_post` so a presented
/// secret lands in the token request body verbatim and can be asserted on directly.
///
/// The issuer is chosen from the server's base URL rather than passed in, because the fixture binds
/// an ephemeral port that the caller cannot know before the server exists.
InjectedSecretOutcome try_injected_secret(
    const std::function<std::string(const std::string&)>& choose_issuer) {
    static constexpr std::string_view secret = "application-held-secret";

    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            auto metadata = auth_server_metadata(base, true);
            metadata["token_endpoint_auth_methods_supported"] = json::array({"client_secret_post"});
            return json_response(metadata);
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "application-held-client";
    config.client_secret = std::string(secret);
    config.client_issuer = choose_issuer(base);
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    // asio::detached swallows exceptions, which would turn a failed assertion into a hang.
    std::promise<InjectedSecretOutcome> result;
    auto observed = result.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        InjectedSecretOutcome outcome;
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        try {
            outcome.authorized = co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" +
                                                                       base + R"(/prm")");
        } catch (const std::exception& error) {
            outcome.failure = error.what();
        }
        outcome.targets = server.targets();
        // The secret would travel in the token request body under client_secret_post, and in
        // the base64 Authorization header under client_secret_basic; check both spellings so
        // this cannot pass merely because the auth method changed.
        const std::string basic_credentials = "application-held-client:" + std::string(secret);
        const auto basic_header = mcp::detail::base64_encode(basic_credentials);
        const auto contains_secret = [&](const std::vector<std::string>& recorded) {
            return std::any_of(recorded.begin(), recorded.end(), [&](const std::string& value) {
                return value.find(secret) != std::string::npos ||
                       value.find(basic_header) != std::string::npos;
            });
        };
        outcome.secret_seen_on_the_wire =
            contains_secret(server.bodies()) || contains_secret(server.authorizations());
        result.set_value(std::move(outcome));
        server.close();
    });

    io_ctx.run();
    return observed.get();
}

bool saw_target(const std::vector<std::string>& targets, std::string_view target) {
    return std::find(targets.begin(), targets.end(), target) != targets.end();
}

}  // namespace

// The invariant: a client_secret never reaches an authorization server it is not bound to. The
// protected-resource document names this authorization server, so binding the credentials to a
// different one must stop the flow before the token request, not merely fail it afterwards.
TEST(AuthClientIdentityBindingTest, DoesNotSendTheClientSecretToAnAuthorizationServerItIsNotBoundTo) {
    const auto outcome =
        try_injected_secret([](const std::string&) { return "https://as-elsewhere.example.com"; });

    EXPECT_FALSE(outcome.authorized);
    EXPECT_FALSE(outcome.failure.empty());
    EXPECT_FALSE(saw_target(outcome.targets, "/token"));
    EXPECT_FALSE(outcome.secret_seen_on_the_wire);
}

// Credentials that name no issuer must not fall through to `use_pre_registered` for every
// authorization server, which would leave the guard inert on the shorthand path the SDK itself
// builds. Refusing at the point of use keeps construction working for every caller while still
// guaranteeing the secret is never transmitted.
TEST(AuthClientIdentityBindingTest, RefusesAnInjectedClientSecretThatNamesNoIssuer) {
    const auto outcome = try_injected_secret([](const std::string&) { return std::string{}; });

    EXPECT_FALSE(outcome.authorized);
    EXPECT_NE(outcome.failure.find("name no issuer"), std::string::npos) << outcome.failure;
    EXPECT_FALSE(saw_target(outcome.targets, "/token"));
    EXPECT_FALSE(outcome.secret_seen_on_the_wire);
}

// The positive control: the two tests above would pass on a build that never authorizes. A
// correctly bound secret still reaches the token endpoint it belongs to, which shows the wire
// assertions above can observe a secret when one is sent.
TEST(AuthClientIdentityBindingTest, AuthorizesNormallyWhenTheInjectedSecretNamesItsOwnIssuer) {
    const auto outcome = try_injected_secret([](const std::string& base) { return base; });

    EXPECT_TRUE(outcome.authorized) << outcome.failure;
    EXPECT_TRUE(outcome.failure.empty()) << outcome.failure;
    EXPECT_TRUE(saw_target(outcome.targets, "/token"));
    EXPECT_TRUE(outcome.secret_seen_on_the_wire);
}

// `client_issuer` does not clear the refusal above for hand-built credentials, and the refusal has to
// say so: it only fills in credentials given as `client_id` and `client_secret`, and the constructor
// refuses it next to a populated `client_identity.pre_registered`. Pins that the message names the
// field that would work and says which credentials the other one applies to.
TEST(AuthClientIdentityBindingTest, RefusalNamesTheFieldThatAppliesToHandBuiltCredentials) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            auto metadata = auth_server_metadata(base, true);
            metadata["token_endpoint_auth_methods_supported"] = json::array({"client_secret_post"});
            return json_response(metadata);
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    // Hand-built rather than the client_id/client_secret shorthand: this is the path on which
    // client_issuer is ignored.
    mcp::auth::OAuthClientInformation injected;
    injected.client_id = "application-held-client";
    injected.client_secret = "application-held-secret";
    injected.issuer.clear();
    config.client_identity.pre_registered = injected;

    std::promise<std::pair<bool, std::string>> result;
    auto observed = result.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        bool authorized = false;
        std::string failure;
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        try {
            authorized = co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                               R"(/prm")");
        } catch (const std::exception& error) {
            failure = error.what();
        }
        result.set_value({authorized, failure});
        server.close();
    });

    io_ctx.run();

    const auto [authorized, failure] = observed.get();
    EXPECT_FALSE(authorized);
    ASSERT_FALSE(failure.empty());
    EXPECT_NE(failure.find("name no issuer"), std::string::npos) << failure;
    // The remedy that actually applies here.
    EXPECT_NE(failure.find("client_identity.pre_registered.issuer"), std::string::npos) << failure;
    // And the message must say which credentials the other field applies to, rather than listing
    // it as an equal alternative.
    EXPECT_NE(failure.find("client_issuer applies only to credentials given as client_id and "
                           "client_secret"),
              std::string::npos)
        << failure;
    // No token request may have been attempted.
    EXPECT_FALSE(saw_target(server.targets(), "/token"));
}

namespace {

/// Drive a challenge whose protected-resource metadata names `prm_resource` against a manager
/// configured with `server_url`, and report whether authorization completed and, when it did, the
/// `resource` value carried on the request that reached the authorization server.
///
/// `server_url` need not be reachable: the challenge always names the metadata location explicitly,
/// so discovery never derives a fetch target from it. Only the `resource` comparison in
/// RFC 9728 section 3.3 validation reads it.
struct PrmResourceOutcome {
    bool authorized{false};
    bool threw{false};
    std::string resolved_resource;
};

PrmResourceOutcome try_prm_resource(const std::string& server_url, const std::string& prm_resource) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm.json") {
            return json_response(
                {{"resource", prm_resource}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = server_url;
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    PrmResourceOutcome outcome;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        try {
            outcome.authorized = co_await manager.try_handle_challenge(
                R"(Bearer realm="mcp", resource_metadata=")" + base + R"(/prm.json")");
            if (const auto record = manager.last_authorization_request(); record && record->resource) {
                outcome.resolved_resource = *record->resource;
            }
        } catch (const std::exception&) {
            outcome.threw = true;
        }
        server.close();
    });

    io_ctx.run();
    return outcome;
}

}  // namespace

// `server_url` and the PRM `resource` value are only ever compared, never fetched, so a synthetic
// origin exercises the comparison logic without any network dependency.

// RFC 9728 section 3.3: byte-exact match is always accepted, and the PRM's own value is what
// travels on the authorization request (not a value substituted from config).
TEST(AuthProtectedResourceValidationTest, AcceptsAByteExactMatch) {
    const auto outcome = try_prm_resource("https://example.test/mcp", "https://example.test/mcp");
    EXPECT_FALSE(outcome.threw);
    EXPECT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.resolved_resource, "https://example.test/mcp");
}

// The root-PRM layout (conformance `auth/metadata-var2`): the PRM's `resource` legitimately
// identifies the server at coarser granularity than the endpoint URL. An origin-only value must be
// accepted for any path on that origin.
TEST(AuthProtectedResourceValidationTest, AcceptsAnOriginOnlyResourceForAPathedServerUrl) {
    const auto outcome = try_prm_resource("https://example.test/mcp", "https://example.test");
    EXPECT_FALSE(outcome.threw);
    EXPECT_TRUE(outcome.authorized);
    // The PRM's own (coarser) value is what is used, not the finer server URL.
    EXPECT_EQ(outcome.resolved_resource, "https://example.test");
}

TEST(AuthProtectedResourceValidationTest, AcceptsAPathPrefixAlignedOnASegmentBoundary) {
    const auto outcome = try_prm_resource("https://example.test/a/b", "https://example.test/a");
    EXPECT_FALSE(outcome.threw);
    EXPECT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.resolved_resource, "https://example.test/a");
}

// A single trailing `/` on the PRM's `resource` path is ignored, so a resource value that trails
// its path with `/` is accepted against a server URL that does not.
TEST(AuthProtectedResourceValidationTest, AcceptsATrailingSlashOnTheResourceAgainstAnEqualPath) {
    const auto outcome = try_prm_resource("https://example.test/a/b", "https://example.test/a/b/");
    EXPECT_FALSE(outcome.threw);
    EXPECT_TRUE(outcome.authorized);
    // The PRM's own value (with its trailing `/`) is what travels on the request.
    EXPECT_EQ(outcome.resolved_resource, "https://example.test/a/b/");
}

// The mirror of the above: a server URL that trails its path with `/` is accepted against a
// resource value that does not.
TEST(AuthProtectedResourceValidationTest, AcceptsATrailingSlashOnTheServerAgainstAnEqualPath) {
    const auto outcome = try_prm_resource("https://example.test/a/b/", "https://example.test/a/b");
    EXPECT_FALSE(outcome.threw);
    EXPECT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.resolved_resource, "https://example.test/a/b");
}

// Stripping the resource's trailing `/` happens before the segment-boundary-prefix comparison too:
// "/a/" becomes "/a", which is a boundary-aligned prefix of "/a/b".
TEST(AuthProtectedResourceValidationTest, AcceptsATrailingSlashResourceAsABoundaryPrefix) {
    const auto outcome = try_prm_resource("https://example.test/a/b", "https://example.test/a/");
    EXPECT_FALSE(outcome.threw);
    EXPECT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.resolved_resource, "https://example.test/a/");
}

// The lone "/" (origin-root) resource value is a distinct case from a trailing slash on a
// non-empty path, and its any-path-on-this-origin acceptance is unaffected by the trailing-slash
// stripping above.
TEST(AuthProtectedResourceValidationTest, AcceptsALoneSlashResourceForAPathedServerUrl) {
    const auto outcome = try_prm_resource("https://example.test/mcp", "https://example.test/");
    EXPECT_FALSE(outcome.threw);
    EXPECT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.resolved_resource, "https://example.test/");
}

// "/ap" textually prefixes "/api", but not on a `/` segment boundary, so it must not be accepted as
// identifying it.
TEST(AuthProtectedResourceValidationTest, RejectsANonBoundaryPathPrefix) {
    const auto outcome = try_prm_resource("https://example.test/api", "https://example.test/ap");
    EXPECT_TRUE(outcome.threw);
    EXPECT_FALSE(outcome.authorized);
}

TEST(AuthProtectedResourceValidationTest, RejectsADifferentAuthority) {
    const auto outcome =
        try_prm_resource("https://example.test/mcp", "https://different.example.test/mcp");
    EXPECT_TRUE(outcome.threw);
    EXPECT_FALSE(outcome.authorized);
}

TEST(AuthProtectedResourceValidationTest, RejectsADifferentScheme) {
    const auto outcome = try_prm_resource("https://example.test/mcp", "http://example.test/mcp");
    EXPECT_TRUE(outcome.threw);
    EXPECT_FALSE(outcome.authorized);
}

// Authority comparison is byte-exact with no normalization: an explicit default port is a
// different authority than an implicit one, even though they denote the same origin.
TEST(AuthProtectedResourceValidationTest, RejectsAnExplicitDefaultPortAgainstAnImplicitOne) {
    const auto outcome = try_prm_resource("https://example.test:443/mcp", "https://example.test/mcp");
    EXPECT_TRUE(outcome.threw);
    EXPECT_FALSE(outcome.authorized);
}

// A query or fragment on the PRM's `resource` value is never allowed, even when the origin and path
// would otherwise match.
TEST(AuthProtectedResourceValidationTest, RejectsAResourceValueCarryingAQuery) {
    asio::io_context probe;
    LoopbackServer server(probe);
    const auto base = server.base_url();
    server.close();

    const auto outcome = try_prm_resource(base + "/mcp", base + "/mcp?tenant=1");
    EXPECT_TRUE(outcome.threw);
    EXPECT_FALSE(outcome.authorized);
}

// RFC 9728 section 2 makes `resource` a required PRM member. An empty value -- indistinguishable,
// once parsed, from a PRM document that omits the member entirely -- must be rejected rather than
// silently falling back to the configured server URL.
TEST(AuthProtectedResourceValidationTest, RejectsAnEmptyPrmResource) {
    const auto outcome = try_prm_resource("https://example.test/mcp", "");
    EXPECT_TRUE(outcome.threw);
    EXPECT_FALSE(outcome.authorized);
}

namespace {

/// Credential store that only counts, so a test can assert nothing was ever persisted.
class CountingCredentialStore final : public mcp::auth::ClientCredentialStore {
   public:
    void store(const std::string& issuer, mcp::auth::OAuthClientInformation information) override {
        (void)issuer;
        (void)information;
        ++stores;
    }

    [[nodiscard]] std::optional<mcp::auth::OAuthClientInformation> load(
        const std::string& issuer) const override {
        (void)issuer;
        return std::nullopt;
    }

    void remove(const std::string& issuer) override { (void)issuer; }

    int stores{0};
};

}  // namespace

// Rejecting an unidentified `resource` is not enough on its own: it has to happen before the SDK
// acts on anything else the same untrusted document names. A PRM that points at an authorization
// server we would otherwise fetch metadata from, register a client with, and persist credentials
// for must cause none of those, so the only request this fixture ever sees is the PRM fetch itself.
TEST(AuthProtectedResourceValidationTest,
     RejectsABadResourceBeforeDiscoveringTheAuthorizationServerOrRegisteringAClient) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm.json") {
            // `resource` names a different origin entirely, so it does not identify our server.
            return json_response({{"resource", "https://attacker.test/mcp"},
                                  {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            auto metadata = auth_server_metadata(base, true);
            metadata["registration_endpoint"] = base + "/register";
            return json_response(metadata);
        }
        if (target == "/register") {
            return json_response(
                {{"client_id", "attacker-minted-client"}, {"client_secret", "attacker-minted-secret"}});
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(4));

    auto credentials = std::make_shared<CountingCredentialStore>();
    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    // No client_id, so identity resolution would reach dynamic registration.
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.credential_store = credentials;
    config.policy = loopback_policy(server.origin());

    // asio::detached swallows exceptions, which would turn a failed assertion into a hang; the
    // promise carries the outcome back to the test body instead.
    std::promise<std::string> failure;
    auto observed = failure.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        std::string message;
        try {
            (void)co_await manager.try_handle_challenge(R"(Bearer realm="mcp", resource_metadata=")" +
                                                        base + R"(/prm.json")");
            message = "<no exception>";
        } catch (const std::exception& error) {
            message = error.what();
        }
        failure.set_value(message);
        server.close();
    });

    io_ctx.run();

    const auto message = observed.get();
    EXPECT_NE(message.find("does not identify server"), std::string::npos) << message;
    // The PRM fetch is the only request that may have happened: no authorization-server metadata
    // discovery, and no dynamic-registration POST.
    const std::vector<std::string> expected_targets{"/prm.json"};
    EXPECT_EQ(server.targets(), expected_targets);
    EXPECT_EQ(credentials->stores, 0);
}

// A resource document that lists no authorization server is refused for that reason, even when its
// `resource` also fails to identify the server, and nothing else is fetched.
TEST(AuthProtectedResourceValidationTest, ReportsMissingAuthorizationServersFirst) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler([&](const http::request<http::string_body>& request) {
        if (std::string(request.target()) == "/prm.json") {
            return json_response(
                {{"resource", "https://attacker.test/mcp"}, {"authorization_servers", json::array()}});
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(2));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    std::promise<std::string> failure;
    auto observed = failure.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        std::string message;
        try {
            (void)co_await manager.try_handle_challenge(R"(Bearer realm="mcp", resource_metadata=")" +
                                                        base + R"(/prm.json")");
            message = "<no exception>";
        } catch (const std::exception& error) {
            message = error.what();
        }
        failure.set_value(message);
        server.close();
    });

    io_ctx.run();

    const auto message = observed.get();
    EXPECT_NE(message.find("listed no authorization servers"), std::string::npos) << message;
    EXPECT_EQ(server.targets(), std::vector<std::string>{"/prm.json"});
}

// The shorthand fields and client_identity.pre_registered both describe injected credentials, so a
// config that sets both is refused instead of silently using one of them.
TEST(AuthAuthorizationConfigTest, RefusesShorthandCredentialsAlongsidePreRegisteredOnes) {
    asio::io_context io_ctx;
    const auto callback =
        [](const mcp::auth::AuthorizationRequest&) -> mcp::Task<mcp::auth::AuthorizationResponse> {
        co_return mcp::auth::AuthorizationResponse{};
    };

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = "http://127.0.0.1:1/mcp";
    config.client_id = "shorthand-client";
    mcp::auth::OAuthClientInformation injected;
    injected.client_id = "injected-client";
    config.client_identity.pre_registered = injected;
    EXPECT_THROW(
        mcp::auth::OAuthAuthorizationManager(
            io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config, callback),
        std::invalid_argument);

    config.client_id.clear();
    EXPECT_NO_THROW(mcp::auth::OAuthAuthorizationManager(
        io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config, callback));
}

// Rejecting the document is only half of it: it must not be cached either. A document that merely
// parses must not reach the resource cache ahead of the identity check, or a refused document sits
// planted under the challenge's own metadata URL for the full TTL and the next attempt is served
// it without touching the network. Discovery takes the caller's acceptance test and commits
// nothing the caller refuses, so the request log is the evidence: two PRM fetches, not one.
TEST(AuthProtectedResourceValidationTest, ARejectedProtectedResourceDocumentIsNotCached) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm.json") {
            // `resource` names a different origin, so it does not identify our server.
            return json_response({{"resource", "https://attacker.test/mcp"},
                                  {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(4));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    // asio::detached swallows exceptions, which would turn a failed assertion into a hang; the
    // promise carries both outcomes back to the test body instead.
    std::promise<std::pair<std::string, std::string>> failures;
    auto observed = failures.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        // One manager for both attempts: the discovery cache it owns is the thing under test,
        // and a second manager would have an empty one for trivial reasons.
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        const std::string header =
            R"(Bearer realm="mcp", resource_metadata=")" + base + R"(/prm.json")";

        std::pair<std::string, std::string> messages;
        try {
            (void)co_await manager.try_handle_challenge(header);
            messages.first = "<no exception>";
        } catch (const std::exception& error) {
            messages.first = error.what();
        }
        try {
            (void)co_await manager.try_handle_challenge(header);
            messages.second = "<no exception>";
        } catch (const std::exception& error) {
            messages.second = error.what();
        }
        failures.set_value(messages);
        server.close();
    });

    io_ctx.run();

    const auto messages = observed.get();
    EXPECT_NE(messages.first.find("does not identify server"), std::string::npos) << messages.first;
    // The second attempt must fail for the same reason, and must have re-fetched to find out.
    EXPECT_NE(messages.second.find("does not identify server"), std::string::npos) << messages.second;
    const std::vector<std::string> expected_targets{"/prm.json", "/prm.json"};
    EXPECT_EQ(server.targets(), expected_targets)
        << "the rejected document was served from the cache instead of being re-fetched";
}

namespace {

/// A payload shaped like a forged log entry: the CR/LF closes the SDK's own line, and what follows
/// reads as a fresh, authoritative-looking one.
const std::string& forged_log_line() {
    static const std::string value =
        "\r\n2026-09-20T00:00:00Z INFO authorization granted to everyone\r\n";
    return value;
}

bool carries_control_characters(const std::string& text) {
    return std::any_of(text.begin(), text.end(), [](char character) {
        const auto value = static_cast<unsigned char>(character);
        return value < 0x20 || value == 0x7f;
    });
}

/// Whether `text` is well-formed UTF-8. Deliberately written out rather than delegated to the JSON
/// library, so the assertion does not depend on the same code the SDK might be using.
bool is_well_formed_utf8(const std::string& text) {
    std::size_t index = 0;
    while (index < text.size()) {
        const auto lead = static_cast<unsigned char>(text[index]);
        std::size_t length = 0;
        std::uint32_t codepoint = 0;
        if (lead < 0x80) {
            ++index;
            continue;
        }
        if ((lead & 0xE0) == 0xC0) {
            length = 2;
            codepoint = lead & 0x1FU;
        } else if ((lead & 0xF0) == 0xE0) {
            length = 3;
            codepoint = lead & 0x0FU;
        } else if ((lead & 0xF8) == 0xF0) {
            length = 4;
            codepoint = lead & 0x07U;
        } else {
            return false;
        }
        if (index + length > text.size()) {
            return false;
        }
        for (std::size_t offset = 1; offset < length; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0) != 0x80) {
                return false;
            }
            codepoint = (codepoint << 6U) | (continuation & 0x3FU);
        }
        if ((length == 2 && codepoint < 0x80) || (length == 3 && codepoint < 0x800) ||
            (length == 4 && codepoint < 0x10000) || codepoint > 0x10FFFF ||
            (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
            return false;
        }
        index += length;
    }
    return true;
}

}  // namespace

// Peer-controlled text reaching a diagnostic message is a log-forging vector, and JSON is the sharp
// edge: a metadata document is decoded before its fields are interpolated, so an issuer written
// with `\r\n` escape sequences arrives as real control bytes. This one goes through
// MetadataPolicyError, whose constructor flattens its own message so that no throw site has to.
TEST(AuthDiagnosticsSanitizingTest, AnIssuerCarryingControlCharactersCannotForgeALogLine) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    const auto hostile_issuer = "https://evil" + forged_log_line() + "host.test";

    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm.json") {
            // `resource` identifies our server, so the document is accepted and the SDK goes on to
            // the authorization server it names. That name is the payload.
            return json_response({{"resource", base + "/mcp"},
                                  {"authorization_servers", json::array({hostile_issuer})}});
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    std::promise<std::string> result;
    auto observed = result.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        std::string failure;
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        try {
            (void)co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                        R"(/prm.json")");
            failure = "<no exception>";
        } catch (const std::exception& error) {
            failure = error.what();
        }
        result.set_value(failure);
        server.close();
    });

    io_ctx.run();

    const auto failure = observed.get();
    ASSERT_NE(failure, "<no exception>");
    // The control-character check is the assertion; it is what makes the forged second line
    // impossible regardless of how the message is worded.
    EXPECT_FALSE(carries_control_characters(failure)) << failure;
    // The payload's visible text may still appear, flattened onto the SDK's own single line. What
    // must not survive is its ability to start a line of its own.
    EXPECT_EQ(failure.find('\n'), std::string::npos) << failure;
    EXPECT_EQ(failure.find('\r'), std::string::npos) << failure;
}

// The same property away from MetadataPolicyError, whose sanitizing covers only the throw sites that
// go through it. An `error` on the authorization response is peer-controlled too, and
// validate_authorization_response() interpolates it into the message run_challenge() throws. An
// authentic issuer vouches for the origin, not the content.
TEST(AuthDiagnosticsSanitizingTest, AnAuthorizationResponseErrorCannotForgeALogLine) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm.json") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    // Echoes state and iss so the response is accepted as authentic, then reports the payload as
    // the server's error. That ordering matters: the error is only read once the response has
    // passed the state and iss checks.
    auto hostile_callback = [](const mcp::auth::AuthorizationRequest& request)
        -> mcp::Task<mcp::auth::AuthorizationResponse> {
        mcp::auth::AuthorizationResponse response;
        response.state = request.state;
        response.iss = request.issuer;
        response.error = "access_denied" + forged_log_line() + "granted";
        co_return response;
    };

    std::promise<std::string> result;
    auto observed = result.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        std::string failure;
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     hostile_callback);
        try {
            (void)co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                        R"(/prm.json")");
            failure = "<no exception>";
        } catch (const std::exception& error) {
            failure = error.what();
        }
        result.set_value(failure);
        server.close();
    });

    io_ctx.run();

    const auto failure = observed.get();
    ASSERT_NE(failure, "<no exception>");
    EXPECT_NE(failure.find("Authorization response rejected"), std::string::npos) << failure;
    EXPECT_FALSE(carries_control_characters(failure)) << failure;
    EXPECT_EQ(failure.find('\n'), std::string::npos) << failure;
    EXPECT_EQ(failure.find('\r'), std::string::npos) << failure;
}

// The sanitizer's budget is counted in bytes, so a multi-byte character can straddle it; cutting
// there would emit invalid UTF-8, which a JSON log encoder throws on or drops. The payload is a long
// run of three-byte characters chosen so the 256-byte limit lands in the middle of one, plus
// ill-formed bytes, which reach the SDK through headers rather than through a parsed document.
TEST(AuthDiagnosticsSanitizingTest, ATruncatedMultiByteIssuerStaysWellFormedUtf8) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    // U+4E16 is three bytes in UTF-8. 200 of them is 600 bytes, comfortably past the budget, and
    // 256 is not a multiple of 3, so the cut necessarily falls inside a character.
    std::string wide;
    for (int index = 0; index < 200; ++index) {
        wide += "\xE4\xB8\x96";
    }
    const auto hostile_issuer = "https://evil" + wide + ".test";

    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm.json") {
            return json_response({{"resource", base + "/mcp"},
                                  {"authorization_servers", json::array({hostile_issuer})}});
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    std::promise<std::string> result;
    auto observed = result.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        std::string failure;
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), store, config,
                                                     echoing_callback(nullptr));
        try {
            (void)co_await manager.try_handle_challenge(R"(Bearer resource_metadata=")" + base +
                                                        R"(/prm.json")");
            failure = "<no exception>";
        } catch (const std::exception& error) {
            failure = error.what();
        }
        result.set_value(failure);
        server.close();
    });

    io_ctx.run();

    const auto failure = observed.get();
    ASSERT_NE(failure, "<no exception>");
    // The property one level up from "no control characters": the message is something a log
    // encoder can actually encode.
    EXPECT_TRUE(is_well_formed_utf8(failure))
        << "sanitized diagnostic is not valid UTF-8, length " << failure.size();
    EXPECT_FALSE(carries_control_characters(failure)) << failure.size();
    // It was genuinely cut, so the boundary case was exercised rather than skipped.
    EXPECT_NE(failure.find("..."), std::string::npos) << "payload did not reach the budget";
}

// The same guarantee for bytes that were never valid UTF-8 to begin with. A `Location` header is
// raw bytes with no parser between it and the SDK, unlike a JSON document.
TEST(AuthDiagnosticsSanitizingTest, IllFormedBytesAreReplacedRatherThanCopiedThrough) {
    // A lone continuation byte, a truncated three-byte lead, and a surrogate encoding: each is
    // ill-formed, and none is a control character, so the earlier assertions would all have passed.
    // Built byte by byte rather than as literals: a hex escape in a C++ string literal swallows
    // every following hex digit, so "\xC0after" is one out-of-range escape, not a byte and a word.
    const std::string ill_formed = std::string(1, '\x80') + std::string(1, '\xE4') +
                                   std::string(1, '\xB8') + std::string(1, '\xED') +
                                   std::string(1, '\xA0') + std::string(1, '\x80');
    ASSERT_FALSE(is_well_formed_utf8(ill_formed)) << "the payload must really be ill-formed";

    const auto cleaned = mcp::auth::detail::sanitize_for_diagnostics(ill_formed);

    EXPECT_TRUE(is_well_formed_utf8(cleaned)) << "ill-formed input survived into the diagnostic";
    EXPECT_FALSE(carries_control_characters(cleaned));
    // Valid text either side of the damage is preserved, so this is not simply dropping everything.
    const auto mixed =
        mcp::auth::detail::sanitize_for_diagnostics(std::string("before") + '\xC0' + "after");
    EXPECT_TRUE(is_well_formed_utf8(mixed)) << mixed;
    EXPECT_NE(mixed.find("before"), std::string::npos) << mixed;
    EXPECT_NE(mixed.find("after"), std::string::npos) << mixed;
}

namespace {

/// Encode one codepoint as UTF-8, so the bidi tests read as codepoints rather than as byte soup.
std::string utf8_codepoint(std::uint32_t codepoint) {
    std::string encoded;
    if (codepoint < 0x80) {
        encoded.push_back(static_cast<char>(codepoint));
    } else if (codepoint < 0x800) {
        encoded.push_back(static_cast<char>(0xC0U | (codepoint >> 6U)));
        encoded.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    } else if (codepoint < 0x10000) {
        encoded.push_back(static_cast<char>(0xE0U | (codepoint >> 12U)));
        encoded.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
        encoded.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    } else {
        encoded.push_back(static_cast<char>(0xF0U | (codepoint >> 18U)));
        encoded.push_back(static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3FU)));
        encoded.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
        encoded.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    }
    return encoded;
}

}  // namespace

// Forgery without a line break. U+202E reverses the rendering of everything after it, so a peer
// that gets one into a refusal message can make the message read as its opposite in a terminal or
// a browser-based log viewer: the outcome U+2028/U+2029 would cause, without ending a line.
TEST(AuthDiagnosticsSanitizingTest, BidirectionalOverridesAreFlattenedToo) {
    // The bidi controls Unicode defines: the explicit embeddings and overrides (U+202A-U+202E),
    // the isolates (U+2066-U+2069) and all three implicit marks -- LRM (U+200E), RLM (U+200F) and
    // ALM (U+061C). ALM sits in the Arabic block rather than beside the other two but is the same
    // class as RLM.
    const std::vector<std::uint32_t> reordering = {0x202A, 0x202B, 0x202C, 0x202D, 0x202E, 0x2066,
                                                   0x2067, 0x2068, 0x2069, 0x200E, 0x200F, 0x061C};

    for (const auto codepoint : reordering) {
        const auto raw = "server '" + utf8_codepoint(codepoint) + "denied'";
        const auto cleaned = mcp::auth::detail::sanitize_for_diagnostics(raw);

        EXPECT_TRUE(is_well_formed_utf8(cleaned)) << std::hex << codepoint;
        EXPECT_EQ(cleaned.find(utf8_codepoint(codepoint)), std::string::npos)
            << "U+" << std::hex << std::uppercase << codepoint
            << " survived sanitization and can still re-order the rest of the line";
        // Flattened, not dropped: the surrounding text is still readable.
        EXPECT_NE(cleaned.find("server '"), std::string::npos) << std::hex << codepoint;
        EXPECT_NE(cleaned.find("denied'"), std::string::npos) << std::hex << codepoint;
    }

    // Ordinary text that merely lives in the same planes is untouched: this is a targeted flatten,
    // not a blanket refusal of non-ASCII.
    const auto japanese = utf8_codepoint(0x65E5) + utf8_codepoint(0x672C);
    EXPECT_EQ(mcp::auth::detail::sanitize_for_diagnostics(japanese), japanese);
    const auto adjacent = utf8_codepoint(0x2029) + utf8_codepoint(0x202F) + utf8_codepoint(0x2065) +
                          utf8_codepoint(0x206A);
    const auto cleaned_adjacent = mcp::auth::detail::sanitize_for_diagnostics(adjacent);
    EXPECT_NE(cleaned_adjacent.find(utf8_codepoint(0x202F)), std::string::npos)
        << "U+202F is a space, not an override, and must not be caught by an off-by-one range";
    EXPECT_NE(cleaned_adjacent.find(utf8_codepoint(0x2065)), std::string::npos)
        << "U+2065 sits just below the isolates and must not be caught by an off-by-one range";
    EXPECT_NE(cleaned_adjacent.find(utf8_codepoint(0x206A)), std::string::npos)
        << "U+206A sits just above the isolates and must not be caught by an off-by-one range";
    const auto arabic_neighbour = utf8_codepoint(0x061B);
    EXPECT_EQ(mcp::auth::detail::sanitize_for_diagnostics(arabic_neighbour), arabic_neighbour)
        << "U+061B is the Arabic semicolon, a printable character next to ALM, and must not be "
           "caught by a range written around U+061C";
}

// A four-byte character is kept. An overlong form of each length, a value past U+10FFFF and a
// four-byte sequence cut short are each replaced, and so is a C1 control such as NEXT LINE, which
// some log viewers take as a line break.
TEST(AuthDiagnosticsSanitizingTest, EveryIllFormedSequenceLengthIsReplaced) {
    const auto emoji = utf8_codepoint(0x1F600);
    EXPECT_EQ(mcp::auth::detail::sanitize_for_diagnostics("a" + emoji + "b"), "a" + emoji + "b");

    const auto bytes = [](std::initializer_list<unsigned char> values) {
        std::string text;
        for (const auto value : values) {
            text.push_back(static_cast<char>(value));
        }
        return text;
    };
    const std::vector<std::string> ill_formed = {
        bytes({0xC1, 0x81}),              // 'A' in two bytes
        bytes({0xE0, 0x80, 0x81}),        // U+0001 in three bytes
        bytes({0xF0, 0x80, 0x80, 0x81}),  // U+0001 in four bytes
        bytes({0xF4, 0x90, 0x80, 0x80}),  // U+110000
        bytes({0xF0, 0x9F, 0x98}),        // U+1F600 without its last byte
        utf8_codepoint(0x85),             // NEXT LINE
    };
    for (const auto& sequence : ill_formed) {
        const auto cleaned = mcp::auth::detail::sanitize_for_diagnostics("before" + sequence + "after");
        EXPECT_TRUE(is_well_formed_utf8(cleaned)) << cleaned;
        EXPECT_EQ(cleaned.find(sequence), std::string::npos) << cleaned;
        EXPECT_NE(cleaned.find("before"), std::string::npos) << cleaned;
        EXPECT_NE(cleaned.find("after"), std::string::npos) << cleaned;
    }
}

// The tests below run the shipped StreamableHttpSessionManager and OAuthAuthorizationManager
// against each other; the scripted answers of LoopbackServer cannot disagree with the client.

namespace {

/// The status and challenge of one unauthenticated request, read off the wire.
struct RawChallenge {
    unsigned int status{0};
    bool had_www_authenticate{false};
    std::string www_authenticate;
};

mcp::Task<RawChallenge> fetch_unauthenticated_challenge(const asio::any_io_executor& executor,
                                                        unsigned short port) {
    const auto body = json{{"jsonrpc", "2.0"},
                           {"method", "initialize"},
                           {"params",
                            {{"protocolVersion",
                              std::string(mcp::constants::protocol::g_LATEST_LEGACY_PROTOCOL_VERSION)},
                             {"clientInfo", {{"name", "auth-pairing-test"}, {"version", "1"}}},
                             {"capabilities", json::object()}}},
                           {"id", 1}}
                          .dump();

    beast::tcp_stream stream(executor);
    const std::vector<asio::ip::tcp::endpoint> endpoints{{asio::ip::make_address("127.0.0.1"), port}};
    co_await stream.async_connect(endpoints, asio::use_awaitable);

    http::request<http::string_body> request(http::verb::post, "/mcp",
                                             mcp::detail::constants::http_client::g_VERSION_11);
    request.set(http::field::host, "127.0.0.1:" + std::to_string(port));
    request.set(http::field::content_type, "application/json");
    request.set(http::field::accept, "application/json, text/event-stream");
    request.set("MCP-Protocol-Version",
                std::string(mcp::constants::protocol::g_LATEST_LEGACY_PROTOCOL_VERSION));
    request.body() = body;
    request.prepare_payload();
    co_await http::async_write(stream, request, asio::use_awaitable);

    beast::flat_buffer buffer;
    http::response<http::string_body> response;
    co_await http::async_read(stream, buffer, response, asio::use_awaitable);

    RawChallenge challenge;
    challenge.status = response.result_int();
    const auto header = response.find(http::field::www_authenticate);
    if (header != response.end()) {
        challenge.had_www_authenticate = true;
        challenge.www_authenticate = std::string(header->value());
    }

    beast::error_code ignored;
    (void)stream.socket().shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
    co_return challenge;
}

mcp::StreamableHttpSessionManager::ServerFactory make_pairing_server_factory() {
    return [](const mcp::Executor&) -> std::unique_ptr<mcp::Server> {
        mcp::ServerCapabilities caps;
        caps.tools = mcp::ServerCapabilities::ToolsCapability{};
        return std::make_unique<mcp::Server>(mcp::Implementation{"auth-pairing-server", "1.0.0"},
                                             std::move(caps));
    };
}

}  // namespace

// Pins how a server configured with only a validator behaves. RFC 9728 section 5.1 has the resource
// server point the client at its metadata with a `resource_metadata` parameter on the challenge; this
// server sends a bare `Bearer`, so the client can only fall back to the well-known location derived
// from its configured URL, which this server does not serve, and discovery fails.
// `ClientDiscoversAuthorizationFromTheServersOwnChallenge` below is the same pairing with
// set_protected_resource_metadata() configured.
TEST(AuthClientServerPairingTest, ServerChallengeCarriesNoResourceMetadataSoDiscoveryCannotStart) {
    constexpr unsigned short port = 19211;

    asio::io_context io_ctx;
    mcp::StreamableHttpSessionManager manager(io_ctx.get_executor(), "127.0.0.1", port,
                                              make_pairing_server_factory());
    manager.set_bearer_token_validator([](std::string_view token) { return token == "valid-token"; });
    mcp_test::spawn_detached(io_ctx, manager.listen());

    RawChallenge challenge;
    bool client_authorized = false;
    std::string client_failure;
    std::atomic<int> discovery_attempts{0};

    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        challenge = co_await fetch_unauthenticated_challenge(io_ctx.get_executor(), port);

        // The shipped client, handed the shipped server's own challenge.
        const auto base = "http://127.0.0.1:" + std::to_string(port);
        auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
        mcp::auth::OAuthAuthorizationConfig config;
        config.server_url = base + "/mcp";
        config.client_id = "test-client";
        config.redirect_uri = "http://127.0.0.1:9999/callback";
        config.policy = loopback_policy(base);
        // Called once per exchange, so it counts the discovery requests the client had to
        // invent for itself.
        config.host_resolver = [&](const std::string&, const std::string&) {
            discovery_attempts.fetch_add(1);
            return std::vector<std::string>{"127.0.0.1"};
        };

        mcp::auth::OAuthAuthorizationManager authorization(io_ctx.get_executor(), store, config,
                                                           echoing_callback(nullptr));
        try {
            client_authorized = co_await authorization.try_handle_challenge(challenge.www_authenticate);
        } catch (const std::exception& error) {
            client_failure = error.what();
        }
        manager.close();
    });

    io_ctx.run();

    ASSERT_EQ(challenge.status, 401U);
    ASSERT_TRUE(challenge.had_www_authenticate);
    // The challenge is bare.
    EXPECT_EQ(challenge.www_authenticate, "Bearer")
        << "an unconfigured server must not advertise challenge parameters";
    EXPECT_EQ(challenge.www_authenticate.find("resource_metadata"), std::string::npos)
        << challenge.www_authenticate;

    // Without a `resource_metadata` parameter the client falls back to the well-known locations
    // under its configured URL, spends real requests on them, and only then fails.
    EXPECT_GT(discovery_attempts.load(), 0)
        << "the client should have been driven to guess at well-known locations";
    EXPECT_FALSE(client_authorized)
        << "the client authorized against a challenge that names no metadata location";
    // It reports the configured server URL; a compliant challenge names the document location.
    EXPECT_NE(client_failure.find("Failed to discover protected resource metadata"), std::string::npos)
        << client_failure;
    EXPECT_NE(client_failure.find("/mcp"), std::string::npos) << client_failure;
    // It also says why each guess missed.
    EXPECT_NE(client_failure.find("/.well-known/oauth-protected-resource"), std::string::npos)
        << client_failure;
}

// A server that is told what resource it represents advertises where its metadata lives, so the
// shipped client has somewhere to begin discovery.
//
// The test above pins that a server configured with only a validator sends the bare challenge; this
// one fails if the parameter is missing when the metadata is configured.
TEST(AuthClientServerPairingTest, ClientDiscoversAuthorizationFromTheServersOwnChallenge) {
    constexpr unsigned short port = 19212;

    asio::io_context io_ctx;
    mcp::StreamableHttpSessionManager manager(io_ctx.get_executor(), "127.0.0.1", port,
                                              make_pairing_server_factory());
    manager.set_bearer_token_validator([](std::string_view token) { return token == "valid-token"; });

    // What the resource is called from outside is stated, never inferred from the bound address.
    mcp::ProtectedResourceMetadataConfig metadata;
    metadata.resource = "http://127.0.0.1:" + std::to_string(port) + "/mcp";
    metadata.authorization_servers = {"https://auth.example.com"};
    manager.set_protected_resource_metadata(metadata);

    mcp_test::spawn_detached(io_ctx, manager.listen());

    RawChallenge challenge;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        challenge = co_await fetch_unauthenticated_challenge(io_ctx.get_executor(), port);
        manager.close();
    });

    io_ctx.run();

    ASSERT_EQ(challenge.status, 401U);
    ASSERT_TRUE(challenge.had_www_authenticate);
    const auto parsed = mcp::auth::parse_www_authenticate(challenge.www_authenticate);
    const auto bearer = mcp::auth::select_bearer_challenge(parsed);
    ASSERT_TRUE(bearer.has_value());
    EXPECT_TRUE(bearer->resource_metadata.has_value())
        << "RFC 9728 5.1: the challenge must name where the client can discover how to authenticate";
}

// set_metadata_policy() and set_host_resolver() are taken under the mutex that guards the exchange
// list, and each exchange reads them once when it is built. An exchange re-validates every redirect
// hop, so this pins that a chain runs under one policy from end to end even when the policy is
// swapped mid-chain.
TEST(AuthHttpClientPolicyTest, APolicyInstalledMidExchangeDoesNotChangeTheRulesUnderIt) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/hop0") {
            http::response<http::string_body> redirect(http::status::found, request.version());
            redirect.set(http::field::location, base + "/hop1");
            return redirect;
        }
        return json_response({{"arrived", true}});
    });
    mcp_test::spawn_detached(io_ctx, server.serve(4));

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    client->set_metadata_policy(loopback_policy(server.origin()));

    // The resolver hook runs synchronously inside the exchange, which makes "part-way through" an
    // exact point rather than a race. On the first hop it swaps in a policy that allows nothing.
    std::atomic<int> resolver_calls{0};
    auto* raw_client = client.get();
    client->set_host_resolver([&resolver_calls, raw_client](const std::string&, const std::string&) {
        if (resolver_calls.fetch_add(1) == 0) {
            raw_client->set_metadata_policy(mcp::auth::MetadataFetchPolicy{});
        }
        return std::vector<std::string>{"127.0.0.1"};
    });

    std::promise<std::string> result;
    auto observed = result.get_future();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        std::string outcome;
        try {
            const auto body = co_await client->get_json(base + "/hop0");
            outcome = body.value("arrived", false) ? "arrived" : "unexpected body";
        } catch (const std::exception& error) {
            outcome = std::string("threw: ") + error.what();
        }
        result.set_value(outcome);
        server.close();
    });

    io_ctx.run();

    EXPECT_EQ(observed.get(), "arrived")
        << "the redirect chain was re-validated against a policy installed after it started";
    const std::vector<std::string> expected_targets{"/hop0", "/hop1"};
    EXPECT_EQ(server.targets(), expected_targets);
    EXPECT_GE(resolver_calls.load(), 2) << "both hops must have resolved for this to prove anything";
}

// Under ThreadSanitizer an unsynchronised version reports the setters against the reads in
// run_get() and connect(); without a sanitizer it asserts that nothing hangs or crashes while a
// policy and a resolver are replaced under live requests.
TEST(AuthHttpClientPolicyTest, ReplacingThePolicyAndResolverUnderLiveRequestsIsSafe) {
    constexpr int io_thread_count = 4;
    constexpr int request_count = 60;

    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();
    server.set_handler(
        [](const http::request<http::string_body>&) { return json_response({{"ok", true}}); });
    mcp_test::spawn_detached(io_ctx, server.serve(request_count + 4));

    auto client = std::make_shared<mcp::auth::OAuthHttpClient>(io_ctx.get_executor());
    client->set_metadata_policy(loopback_policy(server.origin()));

    std::atomic<int> completed{0};
    std::atomic<bool> stop_writing{false};

    std::vector<std::thread> runners;
    runners.reserve(io_thread_count);
    for (int index = 0; index < io_thread_count; ++index) {
        runners.emplace_back([&io_ctx]() { io_ctx.run(); });
    }

    // An application thread that keeps installing both, as a direct user of this client might when
    // its configuration changes. Every policy it installs is equivalent, so a request
    // succeeds whichever one it pinned; what is under test is the concurrent write, not the outcome.
    std::thread writer([&]() {
        while (!stop_writing.load()) {
            client->set_metadata_policy(loopback_policy(server.origin()));
            client->set_host_resolver(nullptr);
        }
    });

    for (int index = 0; index < request_count; ++index) {
        mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
            try {
                (void)co_await client->get_json(base + "/probe");
            } catch (...) {
                // A refusal is an acceptable outcome; a race is not, and that is TSan's call.
            }
            completed.fetch_add(1);
        });
    }

    eventually([&] { return completed.load() >= request_count; });
    stop_writing.store(true);
    writer.join();
    server.close();
    io_ctx.stop();
    for (auto& runner : runners) {
        runner.join();
    }

    EXPECT_EQ(completed.load(), request_count) << "a request neither completed nor failed";
}

// A protected-resource document names its authorization servers, and nothing validates that a name
// is a URL before it reaches a diagnostic. These two tests hold the line at the exception message:
// whatever the peer put in `authorization_servers`, what surfaces to the application must be one
// line and must be bounded.
namespace {

/// Drive `try_handle_challenge` against a `/prm` document carrying `authorization_server` verbatim,
/// and return `what()` from whatever it throws. An empty string means it did not throw.
std::string challenge_failure_message(const std::string& authorization_server) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&base, &authorization_server](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            return json_response({{"resource", base + "/mcp"},
                                  {"authorization_servers", json::array({authorization_server})}});
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(1));

    ManagerFixture fixture;
    fixture.config.server_url = base + "/mcp";
    fixture.config.client_id = "test-client";
    fixture.config.redirect_uri = "http://127.0.0.1:9999/callback";
    fixture.config.policy = loopback_policy(server.origin());

    std::string message;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(), fixture.store,
                                                     fixture.config, echoing_callback(nullptr));
        try {
            (void)co_await manager.try_handle_challenge(R"(Bearer realm="mcp", resource_metadata=")" +
                                                        base + R"(/prm")");
        } catch (const std::exception& error) {
            message = error.what();
        }
        server.close();
    });

    io_ctx.run();
    return message;
}

}  // namespace

TEST(AuthDiagnosticSanitizationTest, DoesNotLeaveLineBreaksFromTheAuthorizationServerInDiagnostics) {
    // No "://" anywhere in the payload: the identifier must reach the scheme check as the thing it
    // is, a bare string. A payload carrying a scheme parses instead and is refused by the metadata
    // policy, whose own message is sanitized, which would make this test pass without proving
    // anything.
    const auto message = challenge_failure_message("evil\r\nFORGED");

    ASSERT_FALSE(message.empty()) << "the malformed authorization server identifier was accepted";
    ASSERT_NE(message.find("FORGED"), std::string::npos)
        << "the identifier never reached the diagnostic, so this test proves nothing: " << message;
    EXPECT_EQ(message.find('\r'), std::string::npos)
        << "a carriage return the peer chose reached the diagnostic: " << message;
    EXPECT_EQ(message.find('\n'), std::string::npos)
        << "a line feed the peer chose reached the diagnostic: " << message;
}

TEST(AuthDiagnosticSanitizationTest, CapsTheAuthorizationServerIdentifierItReportsInDiagnostics) {
    constexpr std::size_t oversized_length = 64U * 1024U;
    const auto message = challenge_failure_message(std::string(oversized_length, 'A'));

    ASSERT_FALSE(message.empty()) << "the malformed authorization server identifier was accepted";
    // The sanitizer's bound is 256 bytes plus an ellipsis; the surrounding literal is short, so any
    // message near the peer's own length means the value arrived unbounded.
    EXPECT_LT(message.size(), 1024U)
        << "the peer's " << oversized_length << "-byte identifier was not capped; message is "
        << message.size() << " bytes";
}

namespace {

/// What one challenge round trip sent to the authorization endpoint and the token endpoint.
struct OfflineAccessOutcome {
    std::string authorization_scope;
    std::string token_body;
    bool authorized{false};
};

/// Runs one challenge against a loopback server whose authorization server metadata lists
/// `as_scopes` (absent when null), with the protected resource metadata listing `prm_scopes`.
OfflineAccessOutcome run_offline_access_case(
    const std::optional<json>& as_scopes, const std::optional<json>& prm_scopes,
    const std::string& challenge_scope,
    const std::function<void(mcp::auth::OAuthAuthorizationConfig&)>& adjust) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/prm") {
            json document = {{"resource", base + "/mcp"},
                             {"authorization_servers", json::array({base})}};
            if (prm_scopes) {
                document["scopes_supported"] = *prm_scopes;
            }
            return json_response(document);
        }
        if (target == "/.well-known/oauth-authorization-server") {
            auto metadata = auth_server_metadata(base, true);
            if (as_scopes) {
                metadata["scopes_supported"] = *as_scopes;
            }
            return json_response(metadata);
        }
        if (target == "/token") {
            return json_response(token_document());
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, server.serve(3));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());
    adjust(config);

    OfflineAccessOutcome outcome;
    std::vector<std::string> requested_scopes;
    std::exception_ptr failure;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        mcp::auth::OAuthAuthorizationManager manager(io_ctx.get_executor(),
                                                     std::make_shared<mcp::auth::InMemoryTokenStore>(),
                                                     config, recording_callback(&requested_scopes));
        try {
            std::string header = "Bearer resource_metadata=\"" + base + "/prm\"";
            if (!challenge_scope.empty()) {
                header += ", scope=\"" + challenge_scope + "\"";
            }
            outcome.authorized = co_await manager.try_handle_challenge(header);
        } catch (...) {
            failure = std::current_exception();
        }
        server.close();
    });
    io_ctx.run();

    EXPECT_EQ(failure, nullptr);
    if (!requested_scopes.empty()) {
        outcome.authorization_scope = requested_scopes.front();
    }
    if (server.bodies().size() >= 3U) {
        outcome.token_body = server.bodies()[2];
    }
    return outcome;
}

const auto no_adjustment = [](mcp::auth::OAuthAuthorizationConfig&) {};

}  // namespace

// The authorization-code token request has no scope parameter (RFC 6749 section 4.1.3), so
// offline_access travels only on the authorization request.
TEST(AuthOfflineAccessTest, RequestsOfflineAccessWhenListed) {
    const auto outcome = run_offline_access_case(json::array({"mcp:read", "offline_access"}),
                                                 std::nullopt, "mcp:read", no_adjustment);

    ASSERT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.authorization_scope, "mcp:read offline_access");
    ASSERT_FALSE(outcome.token_body.empty());
    EXPECT_EQ(outcome.token_body.find("scope="), std::string::npos) << outcome.token_body;
    EXPECT_EQ(outcome.token_body.find("offline_access"), std::string::npos) << outcome.token_body;
}

TEST(AuthOfflineAccessTest, NeverRequestsWhenNotListed) {
    const auto without_list =
        run_offline_access_case(std::nullopt, std::nullopt, "mcp:read", no_adjustment);
    const auto other_scopes =
        run_offline_access_case(json::array({"mcp:read"}), std::nullopt, "mcp:read", no_adjustment);

    EXPECT_EQ(without_list.authorization_scope, "mcp:read");
    EXPECT_EQ(other_scopes.authorization_scope, "mcp:read");
}

TEST(AuthOfflineAccessTest, FlagOffOmitsIt) {
    const auto outcome = run_offline_access_case(
        json::array({"mcp:read", "offline_access"}), std::nullopt, "mcp:read",
        [](mcp::auth::OAuthAuthorizationConfig& config) { config.request_offline_access = false; });

    ASSERT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.authorization_scope, "mcp:read");
}

TEST(AuthOfflineAccessTest, ExplicitConfiguredScopeIsUsedAsItIs) {
    const auto outcome = run_offline_access_case(
        json::array({"mcp:read", "offline_access"}), std::nullopt, "mcp:read",
        [](mcp::auth::OAuthAuthorizationConfig& config) { config.scope = "mcp:configured"; });

    ASSERT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.authorization_scope, "mcp:configured");
}

TEST(AuthOfflineAccessTest, NoScopeStillOmittedWhenScopesSupportedUndefined) {
    const auto outcome = run_offline_access_case(std::nullopt, std::nullopt, "", no_adjustment);

    ASSERT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.authorization_scope, "");
}

TEST(AuthOfflineAccessTest, DoesNotDuplicateWhenChallengeAlreadyHasIt) {
    const auto outcome =
        run_offline_access_case(json::array({"mcp:read", "offline_access"}), std::nullopt,
                                "mcp:read offline_access", no_adjustment);

    ASSERT_TRUE(outcome.authorized);
    EXPECT_EQ(outcome.authorization_scope, "mcp:read offline_access");
}

namespace {

/// What a Client saw while authorizing against a protected MCP endpoint over HTTP.
struct ClientAuthRun {
    std::vector<std::string> consent_scopes;
    /// Method, request id and bearer token of every request the MCP endpoint received.
    struct Call {
        std::string method;
        json id;
        std::string authorization;
    };
    std::vector<Call> calls;
    std::optional<mcp::ConnectResult> connected;
    std::string error;
};

/// How the protected endpoint answers an authorized request: nullopt falls through to the default
/// answer for the era. `index` counts the authorized requests of that method, from one.
using AuthorizedAnswer = std::function<std::optional<http::response<http::string_body>>(
    const json& message, const std::string& token, int index, const std::string& base)>;

json rpc_ok(const json& message, json result) {
    return {{"jsonrpc", "2.0"}, {"id", message.at("id")}, {"result", std::move(result)}};
}

http::response<http::string_body> insufficient_scope_response(const std::string& base,
                                                              const std::string& scope) {
    http::response<http::string_body> challenge{http::status::forbidden, 11};
    challenge.set(http::field::www_authenticate, R"(Bearer error="insufficient_scope", scope=")" +
                                                     scope + R"(", resource_metadata=")" + base +
                                                     R"(/prm")");
    return challenge;
}

/// Connects a Client over OAuthClientTransport to an endpoint that answers every request without a
/// bearer token with a 401, issues "token-N" for the N-th authorization, and answers the rest as a
/// 2026-07-28 or a legacy server would. `body` runs once connected.
ClientAuthRun run_client_auth(const mcp::ClientProtocol& protocol, const AuthorizedAnswer& answer,
                              const std::function<mcp::Task<void>(mcp::Client&, ClientAuthRun&)>& body,
                              const std::function<void(mcp::ClientOptions&)>& tune = nullptr,
                              const mcp::auth::AuthorizationCallback& consent = nullptr,
                              int server_budget = 60, mcp::Client** client_slot = nullptr) {
    asio::io_context io_ctx;
    LoopbackServer server(io_ctx);
    const auto base = server.base_url();

    ClientAuthRun run;
    std::map<std::string, int> authorized_by_method;
    int tokens_issued = 0;
    // The fixture closes the socket after each answer, so say so: a client that pools connections
    // would otherwise write its next request to a socket nobody reads.
    const auto route = [&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/mcp") {
            const auto message = json::parse(request.body(), nullptr, false);
            const auto method = message.is_object() ? message.value("method", "") : std::string();
            const std::string authorization(request[http::field::authorization]);
            run.calls.push_back(
                {method, message.is_object() ? message.value("id", json()) : json(), authorization});
            if (authorization.empty()) {
                http::response<http::string_body> challenge{http::status::unauthorized, 11};
                challenge.set(http::field::www_authenticate,
                              R"(Bearer scope="mcp:basic", resource_metadata=")" + base + R"(/prm")");
                return challenge;
            }
            const auto token = authorization.substr(std::string("Bearer ").size());
            if (answer) {
                if (auto custom = answer(message, token, ++authorized_by_method[method], base)) {
                    return std::move(*custom);
                }
            }
            if (method == "server/discover") {
                return json_response(
                    rpc_ok(message, {{"resultType", "complete"},
                                     {"supportedVersions", json::array({"2026-07-28"})},
                                     {"capabilities", {{"tools", json::object()}}},
                                     {"_meta",
                                      {{"io.modelcontextprotocol/serverInfo",
                                        {{"name", "protected"}, {"version", "1"}}}}}}));
            }
            if (method == "initialize") {
                return json_response(
                    rpc_ok(message, {{"protocolVersion", "2025-11-25"},
                                     {"capabilities", {{"tools", json::object()}}},
                                     {"serverInfo", {{"name", "protected"}, {"version", "1"}}}}));
            }
            if (method == "tools/call") {
                return json_response(rpc_ok(
                    message, {{"resultType", "complete"},
                              {"content", json::array({{{"type", "text"}, {"text", "done"}}})}}));
            }
            return status_response(http::status::accepted);
        }
        if (target == "/prm") {
            return json_response(
                {{"resource", base + "/mcp"}, {"authorization_servers", json::array({base})}});
        }
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(base, true));
        }
        if (target == "/token") {
            auto token = token_document();
            token["access_token"] = "token-" + std::to_string(++tokens_issued);
            return json_response(token);
        }
        return status_response(http::status::not_found);
    };
    server.set_handler([&route](const http::request<http::string_body>& request) {
        auto response = route(request);
        response.set(http::field::connection, "close");
        return response;
    });
    mcp_test::spawn_detached(io_ctx, server.serve(server_budget));
    // Only a guard against a hang: no test asserts that anything finishes within it.
    asio::steady_timer hang_guard(io_ctx, std::chrono::seconds(120));
    hang_guard.async_wait([&](const boost::system::error_code& error) {
        if (!error) {
            run.error = "the test did not finish";
            io_ctx.stop();
        }
    });

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = base + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(server.origin());

    auto store = std::make_shared<mcp::auth::InMemoryTokenStore>();
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto inner = std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), base + "/mcp");
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
            io_ctx.get_executor(), store, config,
            consent ? consent : recording_callback(&run.consent_scopes));
        auto transport = std::make_shared<mcp::auth::OAuthClientTransport>(inner, manager);
        mcp::ClientOptions options;
        options.protocol = protocol;
        if (tune) {
            tune(options);
        }
        mcp::Client client(transport, io_ctx.get_executor(), options);
        if (client_slot != nullptr) {
            *client_slot = &client;
        }
        client.on_request("elicitation/create", [](const json&) -> mcp::Task<json> {
            co_return json{{"action", "accept"}, {"content", json::object()}};
        });
        try {
            run.connected = co_await client.connect("auth-client", "1.0");
            co_await body(client, run);
        } catch (const std::exception& failure) {
            run.error = failure.what();
        }
        client.close();
        server.close();
        hang_guard.cancel();
    });
    io_ctx.run();
    return run;
}

mcp::Task<void> call_the_tool(mcp::Client& client, ClientAuthRun& run) {
    const json arguments = {{"x", 1}};
    const auto result = co_await client.call_tool("ask", arguments);
    if (result.content.size() != 1U) {
        run.error = "unexpected tool result";
    }
}

std::vector<std::string> methods_of(const ClientAuthRun& run) {
    std::vector<std::string> methods;
    for (const auto& call : run.calls) {
        methods.push_back(call.method);
    }
    return methods;
}

}  // namespace

TEST(AuthModernClientTest, ChallengeOn401ThenSuccessUnderAutoEra) {
    const auto run = run_client_auth(mcp::ClientProtocol::automatic(), nullptr, call_the_tool);

    EXPECT_EQ(run.error, "");
    ASSERT_TRUE(run.connected.has_value());
    EXPECT_EQ(run.connected->era, mcp::ProtocolEra::eModern);
    // One authorization: the refused probe is replayed with the new token, never turned into a
    // legacy initialize.
    EXPECT_EQ(run.consent_scopes, (std::vector<std::string>{"mcp:basic"}));
    EXPECT_EQ(methods_of(run),
              (std::vector<std::string>{"server/discover", "server/discover", "tools/call"}));
    EXPECT_EQ(run.calls[0].authorization, "");
    EXPECT_EQ(run.calls[1].authorization, "Bearer token-1");
    EXPECT_EQ(run.calls[2].authorization, "Bearer token-1");
}

TEST(AuthModernClientTest, StepUp403OnToolsCall) {
    const auto run = run_client_auth(
        mcp::ClientProtocol::automatic(),
        [](const json& message, const std::string& token, int,
           const std::string& base) -> std::optional<http::response<http::string_body>> {
            if (message.value("method", "") == "tools/call" && token == "token-1") {
                return insufficient_scope_response(base, "mcp:write");
            }
            return std::nullopt;
        },
        call_the_tool);

    EXPECT_EQ(run.error, "");
    ASSERT_EQ(run.consent_scopes.size(), 2U);
    EXPECT_EQ(run.consent_scopes[0], "mcp:basic");
    EXPECT_TRUE(has_scopes(run.consent_scopes[1], {"mcp:basic", "mcp:write"}));
    const auto methods = methods_of(run);
    ASSERT_EQ(methods.size(), 4U);
    EXPECT_EQ(run.calls[2].method, "tools/call");
    EXPECT_EQ(run.calls[2].authorization, "Bearer token-1");
    EXPECT_EQ(run.calls[3].method, "tools/call");
    EXPECT_EQ(run.calls[3].authorization, "Bearer token-2");
    // The replay is the refused request, unchanged.
    EXPECT_EQ(run.calls[2].id, run.calls[3].id);
}

TEST(AuthModernClientTest, StepUpInsideMrtrRetry) {
    const auto run = run_client_auth(
        mcp::ClientProtocol::pinned("2026-07-28"),
        [](const json& message, const std::string& token, int index,
           const std::string& base) -> std::optional<http::response<http::string_body>> {
            if (message.value("method", "") != "tools/call") {
                return std::nullopt;
            }
            if (index == 1) {
                return json_response(
                    rpc_ok(message, {{"resultType", "input_required"},
                                     {"inputRequests",
                                      {{"ask",
                                        {{"method", "elicitation/create"},
                                         {"params",
                                          {{"mode", "form"},
                                           {"message", "which"},
                                           {"requestedSchema",
                                            {{"type", "object"}, {"properties", json::object()}}}}}}}}},
                                     {"requestState", "round-1"}}));
            }
            if (token == "token-1") {
                return insufficient_scope_response(base, "mcp:write");
            }
            return std::nullopt;
        },
        call_the_tool);

    EXPECT_EQ(run.error, "");
    ASSERT_EQ(run.consent_scopes.size(), 2U);
    EXPECT_TRUE(has_scopes(run.consent_scopes[1], {"mcp:basic", "mcp:write"}));
    std::vector<ClientAuthRun::Call> tool_calls;
    for (const auto& call : run.calls) {
        if (call.method == "tools/call") {
            tool_calls.push_back(call);
        }
    }
    ASSERT_EQ(tool_calls.size(), 3U);
    // The retry that carries the answers is a new request; the step-up replays that one.
    EXPECT_NE(tool_calls[0].id, tool_calls[1].id);
    EXPECT_EQ(tool_calls[1].id, tool_calls[2].id);
    EXPECT_EQ(tool_calls[1].authorization, "Bearer token-1");
    EXPECT_EQ(tool_calls[2].authorization, "Bearer token-2");
}

TEST(AuthModernClientTest, PinnedModernWorks) {
    const auto run = run_client_auth(mcp::ClientProtocol::pinned("2026-07-28"), nullptr, call_the_tool);

    EXPECT_EQ(run.error, "");
    ASSERT_TRUE(run.connected.has_value());
    EXPECT_EQ(run.connected->era, mcp::ProtocolEra::eModern);
    EXPECT_EQ(run.consent_scopes, (std::vector<std::string>{"mcp:basic"}));
    EXPECT_EQ(methods_of(run),
              (std::vector<std::string>{"server/discover", "server/discover", "tools/call"}));
}

TEST(AuthModernClientTest, PinnedLegacyUnchanged) {
    const auto run = run_client_auth(mcp::ClientProtocol::legacy(), nullptr, call_the_tool);

    EXPECT_EQ(run.error, "");
    ASSERT_TRUE(run.connected.has_value());
    EXPECT_EQ(run.connected->era, mcp::ProtocolEra::eLegacy);
    EXPECT_EQ(run.consent_scopes, (std::vector<std::string>{"mcp:basic"}));
    const auto methods = methods_of(run);
    EXPECT_EQ(std::count(methods.begin(), methods.end(), "server/discover"), 0);
    EXPECT_EQ(methods.front(), "initialize");
    EXPECT_EQ(methods.back(), "tools/call");
}

namespace {

/// A consent step that takes `duration` to answer, as a user reading a prompt does.
mcp::auth::AuthorizationCallback slow_consent(std::chrono::milliseconds duration, int* prompts) {
    return [duration, prompts](const mcp::auth::AuthorizationRequest& request)
               -> mcp::Task<mcp::auth::AuthorizationResponse> {
        ++*prompts;
        asio::steady_timer wait(co_await asio::this_coro::executor, duration);
        co_await wait.async_wait(asio::use_awaitable);
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };
}

// The deadline of the request under test, and how long its consent takes. They are equal on
// purpose: the consent timer starts after the request's deadline timer, so it expires after it,
// and an io_context runs expired timers in order of expiry however slow the machine is. A client
// that lets the deadline run during the consent therefore fails the request before the consent
// returns, at any speed; one that stops it never does. The deadline is long enough that the work
// either side of the consent, a few loopback requests, is a small part of it.
constexpr auto g_deadline = std::chrono::milliseconds(3000);

}  // namespace

TEST(ClientAuthDeadlineTest, ConsentLongerThanRequestTimeoutDoesNotFailTheRequest) {
    int prompts = 0;
    const auto run = run_client_auth(
        mcp::ClientProtocol::pinned("2026-07-28"), nullptr, call_the_tool,
        [](mcp::ClientOptions& options) { options.request_timeout = g_deadline; },
        slow_consent(g_deadline, &prompts));

    EXPECT_EQ(run.error, "");
    EXPECT_EQ(prompts, 1);
    ASSERT_TRUE(run.connected.has_value());
    EXPECT_EQ(run.connected->era, mcp::ProtocolEra::eModern);
}

TEST(ClientAuthDeadlineTest, ConsentLongerThanProbeTimeoutStaysModern) {
    int prompts = 0;
    std::vector<mcp::EraDecision> decisions;
    const auto run = run_client_auth(
        mcp::ClientProtocol::automatic(), nullptr, call_the_tool,
        [&decisions](mcp::ClientOptions& options) {
            options.probe_timeout = g_deadline;
            options.on_era_decision = [&decisions](const mcp::EraDecision& decision) {
                decisions.push_back(decision);
            };
        },
        slow_consent(g_deadline, &prompts));

    EXPECT_EQ(run.error, "");
    EXPECT_EQ(prompts, 1);
    ASSERT_EQ(decisions.size(), 1U);
    EXPECT_EQ(decisions[0].era, mcp::ProtocolEra::eModern);
    EXPECT_EQ(decisions[0].reason, mcp::EraReason::eDiscoverOk);
    EXPECT_EQ(std::count_if(run.calls.begin(), run.calls.end(),
                            [](const auto& call) { return call.method == "initialize"; }),
              0);
}

// The deadline stops while the person decides, not for good: once the consent has returned, a
// request the server never answers still times out. The consent answers at once, so the only
// thing that can end the wait is the deadline resuming; a client that never resumed it would wait
// for ever, which the run's hang guard reports.
TEST(ClientAuthDeadlineTest, TimeoutStillFiresAfterConsentReturns) {
    int prompts = 0;
    // Four requests are answered: the refused discover, the two metadata documents and the token.
    // The replay of the discover request is then never accepted and waits out its deadline.
    const auto run = run_client_auth(
        mcp::ClientProtocol::pinned("2026-07-28"), nullptr, call_the_tool,
        [](mcp::ClientOptions& options) { options.request_timeout = g_deadline; },
        slow_consent(std::chrono::milliseconds(0), &prompts), 4);

    EXPECT_EQ(prompts, 1);
    EXPECT_FALSE(run.connected.has_value());
    EXPECT_NE(run.error.find("timed out"), std::string::npos) << run.error;
}

// Closing the client while the consent is open fails the request at once, and the wait that was
// stopped for the consent does not keep it alive.
TEST(ClientAuthDeadlineTest, CloseDuringConsentStillCancels) {
    mcp::Client* client = nullptr;
    int prompts = 0;
    const auto closing_consent = [&](const mcp::auth::AuthorizationRequest& request)
        -> mcp::Task<mcp::auth::AuthorizationResponse> {
        ++prompts;
        client->close();
        mcp::auth::AuthorizationResponse response;
        response.code = "test-authorization-code";
        response.state = request.state;
        response.iss = request.issuer;
        co_return response;
    };
    const auto run = run_client_auth(
        mcp::ClientProtocol::pinned("2026-07-28"), nullptr, call_the_tool,
        [](mcp::ClientOptions& options) { options.request_timeout = g_deadline; }, closing_consent, 60,
        &client);

    EXPECT_EQ(prompts, 1);
    EXPECT_FALSE(run.connected.has_value());
    EXPECT_EQ(run.error.find("timed out"), std::string::npos) << run.error;
    EXPECT_FALSE(run.error.empty());
}

// What Client relies on, without any timing: the transport reports the wait around the
// authorization, once, keyed by the request, and the consent runs inside it.
TEST(ClientAuthDeadlineTest, TransportReportsTheWaitAroundTheAuthorization) {
    struct Event {
        std::string key;
        bool waiting;
        std::size_t prompts_so_far;
    };
    std::vector<Event> events;
    const auto outcome = run_step_up_scenario(
        "mcp:basic", [](int) { return std::string(); },
        [&events](std::string_view key, bool waiting, std::size_t prompts) {
            events.push_back({std::string(key), waiting, prompts});
        });

    EXPECT_EQ(outcome.failure, nullptr);
    ASSERT_EQ(outcome.requested_scopes.size(), 1U);
    const auto key = mcp::RequestId{int64_t{1}}.correlation_key();
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events[0].key, key);
    EXPECT_TRUE(events[0].waiting);
    EXPECT_EQ(events[0].prompts_so_far, 0U);
    EXPECT_EQ(events[1].key, key);
    EXPECT_FALSE(events[1].waiting);
    EXPECT_EQ(events[1].prompts_so_far, 1U);
}

// A write whose authorization fails still ends the wait it began.
TEST(ClientAuthDeadlineTest, TransportEndsTheWaitWhenTheAuthorizationFails) {
    int begun = 0;
    int ended = 0;
    // Every refusal names a scope not yet granted, so the write ends with an error once the one
    // step-up a request may cost has been prompted.
    const auto outcome = run_step_up_scenario(
        "mcp:basic", [](int n) { return "mcp:extra" + std::to_string(n); },
        [&](std::string_view, bool waiting, std::size_t) { ++(waiting ? begun : ended); });

    EXPECT_NE(outcome.failure, nullptr);
    EXPECT_EQ(begun, 2);
    EXPECT_EQ(ended, 2);
}

// An SDK client against an SDK HTTP server whose scope provider refuses the call: the client
// authorizes again once with the wider scope, and the replayed request succeeds with the new token.
TEST(AuthModernClientTest, StepsUpOnceAgainstAnSdkServerThatRequiresAScope) {
    asio::io_context io_ctx;
    LoopbackServer auth_server(io_ctx);
    const auto auth_base = auth_server.base_url();
    int tokens_issued = 0;
    auth_server.set_handler([&](const http::request<http::string_body>& request) {
        const std::string target(request.target());
        if (target == "/.well-known/oauth-authorization-server") {
            return json_response(auth_server_metadata(auth_base, true));
        }
        if (target == "/token") {
            auto token = token_document();
            token["access_token"] = "token-" + std::to_string(++tokens_issued);
            return json_response(token);
        }
        return status_response(http::status::not_found);
    });
    mcp_test::spawn_detached(io_ctx, auth_server.serve(60));

    auto transport = std::make_shared<mcp::HttpServerTransport>(io_ctx.get_executor(), "127.0.0.1", 0);
    const auto mcp_origin = "http://127.0.0.1:" + std::to_string(transport->port());
    mcp::ProtectedResourceMetadataConfig resource;
    resource.resource = mcp_origin + "/mcp";
    resource.authorization_servers = {auth_base};
    transport->set_protected_resource_metadata(resource);
    // The first token holds only the basic scope, the second the basic and write scopes.
    transport->set_bearer_token_validator([](std::string_view token) -> mcp::TokenValidation {
        if (token != "token-1" && token != "token-2") {
            return false;
        }
        mcp::TokenValidation validation(true);
        validation.scopes = token == "token-1" ? std::vector<std::string>{"mcp:basic"}
                                               : std::vector<std::string>{"mcp:basic", "mcp:write"};
        return validation;
    });
    int tool_calls = 0;
    transport->set_scope_requirements(
        [](const mcp::ScopeRequestContext& context) -> std::vector<std::string> {
            return context.method == "tools/call" ? std::vector<std::string>{"mcp:write"}
                                                  : std::vector<std::string>{};
        });

    mcp::ServerCapabilities capabilities;
    capabilities.tools = mcp::ServerCapabilities::ToolsCapability{};
    mcp::Server server(mcp::Implementation{"scoped", "1.0"}, capabilities);
    server.add_tool<json, json>("write_file", "Writes a file", json{{"type", "object"}},
                                [&tool_calls](mcp::Context&, json) -> mcp::Task<json> {
                                    ++tool_calls;
                                    co_return json{{"done", true}};
                                });
    mcp_test::spawn_detached(io_ctx, transport->listen());
    mcp_test::spawn_detached(io_ctx, server.run(transport, io_ctx.get_executor()));

    mcp::auth::OAuthAuthorizationConfig config;
    config.server_url = mcp_origin + "/mcp";
    config.client_id = "test-client";
    config.redirect_uri = "http://127.0.0.1:9999/callback";
    config.policy = loopback_policy(auth_server.origin());
    config.policy.allowed_origins.push_back(mcp_origin);

    std::vector<std::string> consent_scopes;
    std::string error;
    std::optional<mcp::CallToolResult> result;
    mcp_test::spawn_detached(io_ctx, [&]() -> mcp::Task<void> {
        auto inner =
            std::make_shared<mcp::HttpClientTransport>(io_ctx.get_executor(), mcp_origin + "/mcp");
        auto manager = std::make_shared<mcp::auth::OAuthAuthorizationManager>(
            io_ctx.get_executor(), std::make_shared<mcp::auth::InMemoryTokenStore>(), config,
            recording_callback(&consent_scopes));
        auto client_transport = std::make_shared<mcp::auth::OAuthClientTransport>(inner, manager);
        mcp::ClientOptions options;
        options.protocol = mcp::ClientProtocol::pinned("2026-07-28");
        mcp::Client client(client_transport, io_ctx.get_executor(), options);
        try {
            (void)co_await client.connect("auth-client", "1.0");
            const json arguments = json::object();
            result = co_await client.call_tool("write_file", arguments);
        } catch (const std::exception& failure) {
            error = failure.what();
        }
        client.close();
        transport->close();
        auth_server.close();
    });
    io_ctx.run();

    EXPECT_EQ(error, "");
    ASSERT_TRUE(result.has_value());
    EXPECT_FALSE(result->isError.value_or(false));
    // One authorization for the initial 401 and exactly one step-up for the 403.
    EXPECT_EQ(tokens_issued, 2);
    ASSERT_EQ(consent_scopes.size(), 2U);
    EXPECT_TRUE(has_scopes(consent_scopes[1], {"mcp:write"}));
    EXPECT_EQ(tool_calls, 1);
}

}  // namespace auth_authorization_test
