#pragma once

#include <mcp/core/constants.hpp>
#include <mcp/core/export.hpp>
#include <mcp/transport/transport.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace mcp {

namespace detail {
struct TlsContextAccess;
}  // namespace detail

/** @brief The lowest TLS version a connection accepts. */
enum class TlsVersion : std::uint8_t {
    eTls12,  ///< TLS 1.2 and TLS 1.3.
    eTls13,  ///< TLS 1.3 only.
};

/**
 * @brief How a client checks the servers it reaches over TLS, and the certificate it shows them.
 *
 * Certificates and host names are always verified; there is no option to skip either. A server
 * certificate must name the host in a subject alternative name: the host name of the URL, or its
 * IP address when the URL names one. A wildcard covers one whole label.
 */
struct TlsClientOptions {
    /// Trust the certificate authorities of the operating system: the system's CA bundle on Linux
    /// and the BSDs, the Keychain on macOS, the ROOT store on Windows. The authorities named below
    /// are trusted as well. When false, only those are, and at least one must be named.
    bool use_system_roots{true};
    /// PEM files of trusted certificate authorities.
    std::vector<std::filesystem::path> ca_files;
    /// Directories of trusted certificate authorities in OpenSSL's hashed layout (`c_rehash`).
    std::vector<std::filesystem::path> ca_dirs;
    /// Trusted certificate authorities as PEM text.
    std::vector<std::string> ca_pem;
    /// PEM file of the client certificate, followed by its intermediates, for servers that require
    /// one (mutual TLS). Needs client_key_file.
    std::filesystem::path client_certificate_file;
    /// PEM file of the client certificate's private key.
    std::filesystem::path client_key_file;
    /// Returns the passphrase of an encrypted client key. Called on the thread that creates the
    /// context; an exception it throws makes TlsClientContext::create() throw TlsConfigError, and
    /// so does an encrypted key without it.
    std::function<std::string()> key_password;
    /// The lowest TLS version accepted.
    TlsVersion min_version{TlsVersion::eTls12};
};

/**
 * @brief Client TLS settings ready for connections: trusted authorities loaded, client
 * certificate checked.
 *
 * Immutable once created and safe to share between transports and threads. Create one and hand it
 * to every transport and OAuth client that should trust the same servers, so the files are read
 * once. The system's certificate authorities are read once per process; a process started before
 * a change to them does not see it.
 */
class MCP_API TlsClientContext {
   public:
    /**
     * @brief Read the files the options name and build a context.
     * @throws TlsConfigError When a file cannot be read or parsed, the client key does not match
     *         the certificate, or no certificate authority is trusted.
     */
    [[nodiscard]] static std::shared_ptr<const TlsClientContext> create(
        const TlsClientOptions& options);

    ~TlsClientContext();
    TlsClientContext(const TlsClientContext&) = delete;
    TlsClientContext& operator=(const TlsClientContext&) = delete;
    TlsClientContext(TlsClientContext&&) = delete;
    TlsClientContext& operator=(TlsClientContext&&) = delete;

   private:
    struct Impl;
    explicit TlsClientContext(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> impl_;
    friend struct detail::TlsContextAccess;
};

/**
 * @brief The certificate a server shows its clients over TLS, and whether clients must show one.
 *
 * The certificate chain and the key are each given as a file or as PEM text, not both.
 */
struct TlsServerOptions {
    /** @brief Whether the server asks each client for a certificate. */
    enum class ClientAuth : std::uint8_t {
        eNone,      ///< Clients show no certificate.
        eRequired,  ///< A client must show a certificate from one of the client authorities below.
    };

    /// PEM file of the server certificate, followed by its intermediates.
    std::filesystem::path certificate_chain_file;
    /// The server certificate and its intermediates as PEM text.
    std::string certificate_chain_pem;
    /// PEM file of the server certificate's private key.
    std::filesystem::path private_key_file;
    /// The private key as PEM text.
    std::string private_key_pem;
    /// Returns the passphrase of an encrypted key. Called on the thread that creates the context;
    /// an exception it throws makes TlsServerContext::create() throw TlsConfigError, and so does an
    /// encrypted key without it.
    std::function<std::string()> key_password;
    /// Whether clients must show a certificate (mutual TLS).
    ClientAuth client_auth{ClientAuth::eNone};
    /// PEM files of the authorities client certificates must chain to. Needs ClientAuth::eRequired.
    std::vector<std::filesystem::path> client_ca_files;
    /// The authorities client certificates must chain to, as PEM text. Needs
    /// ClientAuth::eRequired.
    std::vector<std::string> client_ca_pem;
    /// The lowest TLS version accepted.
    TlsVersion min_version{TlsVersion::eTls12};
    /// How long an HTTP server transport waits for a client to finish the handshake. Zero or less
    /// means no limit. A WebSocketServerTransport uses its own handshake timeout instead.
    std::chrono::milliseconds handshake_timeout{mcp::constants::tls::g_DEFAULT_HANDSHAKE_TIMEOUT};
    /// Handshakes an HTTP server transport runs at once; a connection past it is closed as soon as
    /// it is accepted. Zero takes a quarter of HttpConnectionLimits::max_connections as resolved,
    /// and at least one.
    std::size_t max_pending_handshakes{0};
};

/**
 * @brief Server TLS settings ready for connections: certificate and key loaded and checked.
 *
 * Immutable once created and safe to share between transports and threads.
 */
class MCP_API TlsServerContext {
   public:
    /**
     * @brief Read what the options name and build a context.
     * @throws TlsConfigError When a certificate or key is missing or cannot be read, the key does
     *         not match the certificate, or the client authorities do not fit client_auth.
     */
    [[nodiscard]] static std::shared_ptr<const TlsServerContext> create(
        const TlsServerOptions& options);

    ~TlsServerContext();
    TlsServerContext(const TlsServerContext&) = delete;
    TlsServerContext& operator=(const TlsServerContext&) = delete;
    TlsServerContext(TlsServerContext&&) = delete;
    TlsServerContext& operator=(TlsServerContext&&) = delete;

   private:
    struct Impl;
    explicit TlsServerContext(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> impl_;
    friend struct detail::TlsContextAccess;
};

/** @brief TLS settings that cannot be used: a file that cannot be read, a key that does not match. */
class MCP_API TlsConfigError : public std::runtime_error {
   public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief A TLS connection failed.
 *
 * @details Its TransportError::kind() is TransportError::Kind::eIo for Reason::eTruncated and
 * TransportError::Kind::eConnect for a failed handshake.
 */
class MCP_API TlsError : public TransportError {
   public:
    /** @brief What went wrong. */
    enum class Reason : std::uint8_t {
        eUntrustedCertificate,  ///< The certificate does not chain to a trusted authority.
        eExpiredCertificate,    ///< The certificate has expired or is not valid yet.
        eHostnameMismatch,      ///< The certificate does not name the host.
        eProtocolVersion,       ///< The two sides have no TLS version in common.
        eNotTls,                ///< The peer does not speak TLS, such as a plain HTTP server.
        eHandshakeFailed,       ///< The handshake failed for another reason.
        eHandshakeTimeout,      ///< The handshake did not finish in time.
        eTruncated,             ///< The connection ended without the peer's close_notify, mid-message.
    };

    TlsError(Reason reason, const std::string& message)
        : TransportError(reason == Reason::eTruncated ? Kind::eIo : Kind::eConnect, message),
          reason_(reason) {}

    /** @return What went wrong. */
    [[nodiscard]] Reason reason() const noexcept { return reason_; }

   private:
    Reason reason_;
};

}  // namespace mcp
