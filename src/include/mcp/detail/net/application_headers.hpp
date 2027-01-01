#pragma once

#include "mcp/detail/constants.hpp"
#include "mcp/detail/net/param_headers.hpp"
#include "mcp/detail/text/diagnostic_text.hpp"

#include <boost/beast/http/field.hpp>

#include <algorithm>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace mcp::detail {

/// Whether every byte of @p value is an RFC 9110 field-value character: VCHAR, obs-text, SP or HTAB.
inline bool is_field_value(std::string_view value) {
    return std::ranges::all_of(value, [](char raw) {
        const auto byte = static_cast<unsigned char>(raw);
        return byte == '\t' ||
               (byte >= constants::unicode::g_C0_CONTROLS_END && byte != constants::unicode::g_DELETE);
    });
}

/// Whether @p custom names Authorization, in any case.
inline bool holds_authorization(
    const std::shared_ptr<const std::map<std::string, std::string>>& custom) {
    return custom && std::ranges::any_of(*custom, [](const auto& entry) {
               return equals_ignoring_case(entry.first, "Authorization");
           });
}

/// The headers a client transport sends for the application, as they were set when a request
/// started.
struct ApplicationHeaders {
    std::function<std::string()> bearer_token_provider;
    /// Null when none are set.
    std::shared_ptr<const std::map<std::string, std::string>> custom;

    [[nodiscard]] bool may_send_authorization() const {
        return bearer_token_provider || holds_authorization(custom);
    }

    /// Adds the custom headers to @p request, and Authorization when the provider gives a token.
    template <typename Request>
    void apply(Request& request) const {
        if (custom) {
            for (const auto& [name, value] : *custom) {
                request.set(name, value);
            }
        }
        if (bearer_token_provider) {
            const auto token = bearer_token_provider();
            if (!is_field_value(token)) {
                throw std::invalid_argument("The bearer token holds a control character");
            }
            if (!token.empty()) {
                request.set(boost::beast::http::field::authorization, "Bearer " + token);
            }
        }
    }
};

/// Throws std::invalid_argument unless every header of @p headers can go on a request: its name an
/// RFC 9110 token that is not reserved (constants::http_client::g_RESERVED_HEADERS and
/// g_RESERVED_HEADER_PREFIX) and that no other name matches without regard to case, its value
/// RFC 9110 field-value characters (VCHAR, obs-text, SP and HTAB), and neither longer than
/// constants::http_client::g_MAX_CUSTOM_HEADER_BYTES.
inline void validate_custom_headers(const std::map<std::string, std::string>& headers) {
    constexpr std::string_view prefix = constants::http_client::g_RESERVED_HEADER_PREFIX;
    constexpr std::size_t max_bytes = constants::http_client::g_MAX_CUSTOM_HEADER_BYTES;
    for (auto entry = headers.begin(); entry != headers.end(); ++entry) {
        const std::string_view name = entry->first;
        if (name.size() > max_bytes) {
            throw std::invalid_argument("A header name is longer than " + std::to_string(max_bytes) +
                                        " bytes");
        }
        if (!is_http_token(name)) {
            throw std::invalid_argument("The header name \"" + sanitize_for_diagnostics(name) +
                                        "\" is not an HTTP token");
        }
        const auto is_name = [name](std::string_view reserved) {
            return equals_ignoring_case(name, reserved);
        };
        if (std::ranges::any_of(constants::http_client::g_RESERVED_HEADERS, is_name) ||
            equals_ignoring_case(name.substr(0, prefix.size()), prefix)) {
            throw std::invalid_argument("The transport reserves the header " + entry->first);
        }
        if (std::ranges::any_of(std::next(entry), headers.end(), [name](const auto& other) {
                return equals_ignoring_case(name, other.first);
            })) {
            throw std::invalid_argument("The header " + entry->first +
                                        " is named twice, in different case");
        }
        if (!is_field_value(entry->second)) {
            throw std::invalid_argument("The value of the header " + entry->first +
                                        " holds a control character");
        }
        if (entry->second.size() > max_bytes) {
            throw std::invalid_argument("The value of the header " + entry->first + " is longer than " +
                                        std::to_string(max_bytes) + " bytes");
        }
    }
}

/// The bearer token provider and custom headers of a client transport, which may not both send
/// Authorization. Safe to use from any thread.
class ApplicationHeaderSettings {
   public:
    /// @throws std::invalid_argument When validate_custom_headers() refuses @p headers, or they hold
    /// Authorization while a provider is set; nothing changes then.
    void set_custom_headers(std::map<std::string, std::string> headers) {
        validate_custom_headers(headers);
        std::shared_ptr<const std::map<std::string, std::string>> custom;
        if (!headers.empty()) {
            custom = std::make_shared<const std::map<std::string, std::string>>(std::move(headers));
        }
        std::scoped_lock lock(mutex_);
        if (current_.bearer_token_provider && holds_authorization(custom)) {
            throw std::invalid_argument(
                "An Authorization header cannot be set while a bearer token provider is set");
        }
        current_.custom = std::move(custom);
    }

    /// @throws std::invalid_argument When @p provider is set while the custom headers hold
    /// Authorization; nothing changes then.
    void set_bearer_token_provider(std::function<std::string()> provider) {
        std::scoped_lock lock(mutex_);
        if (provider && holds_authorization(current_.custom)) {
            throw std::invalid_argument(
                "A bearer token provider cannot be set while the custom headers hold Authorization");
        }
        current_.bearer_token_provider = std::move(provider);
    }

    [[nodiscard]] ApplicationHeaders pin() const {
        std::scoped_lock lock(mutex_);
        return current_;
    }

   private:
    mutable std::mutex mutex_;
    ApplicationHeaders current_;
};

}  // namespace mcp::detail
