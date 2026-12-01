#pragma once

#include <mcp/core/export.hpp>

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>

namespace mcp {

/**
 * @brief Thrown by a request handler to answer its request with a JSON-RPC error.
 *
 * @details The answer carries the code, message and data given here, in every protocol revision,
 * so that a handler can say what is wrong with the request, such as
 * `mcp::constants::jsonrpc::g_INVALID_PARAMS` for a prompt name or completion argument the server
 * does not know. Any other exception a handler throws is answered with
 * `mcp::constants::jsonrpc::g_INTERNAL_ERROR`. A tool handler that throws it answers with this
 * error instead of a tool error result; a tool that ran and failed reports a CallToolResult whose
 * `isError` is true instead. A task's handler that throws it fails the task with this error.
 */
class MCP_API RequestError : public std::runtime_error {
   public:
    /**
     * @param code The JSON-RPC error code.
     * @param message The error message.
     * @param data The error's `data`, or null to send none.
     */
    RequestError(int code, const std::string& message, nlohmann::json data = nullptr);

    /// The JSON-RPC error code.
    [[nodiscard]] int code() const noexcept { return code_; }

    /// The error's `data`, null when it has none.
    [[nodiscard]] const nlohmann::json& data() const noexcept { return data_; }

   private:
    int code_;
    nlohmann::json data_;
};

}  // namespace mcp
