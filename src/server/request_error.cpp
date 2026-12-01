#include <mcp/server/request_error.hpp>

#include <utility>

namespace mcp {

RequestError::RequestError(int code, const std::string& message, nlohmann::json data)
    : std::runtime_error(message), code_(code), data_(std::move(data)) {}

}  // namespace mcp
