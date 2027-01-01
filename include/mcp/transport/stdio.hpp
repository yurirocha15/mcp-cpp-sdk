#pragma once

#include <mcp/core/executor.hpp>
#include <mcp/core/export.hpp>
#include <mcp/transport/transport.hpp>

#include <cstddef>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace mcp {

/**
 * @brief Transport implementation for newline-delimited stdio communication.
 *
 * Reads JSON-RPC messages line-by-line from an input stream and writes
 * responses to an output stream. By default uses std::cin / std::cout,
 * but accepts arbitrary streams for testing.
 *
 * @warning On the stdio transport the output stream *is* the protocol channel.
 * With the default std::cout, any other write to stdout (a stray printf, a
 * logging library's default sink) lands between framed messages and the peer's
 * parser rejects it; the transport cannot detect this. Applications that cannot
 * guarantee a silent stdout should use create_owning_stdout().
 */
class MCP_API StdioTransport final : public ITransport {
   public:
    /**
     * @brief Construct a StdioTransport.
     *
     * @param executor The executor to use for async operations.
     * @param input    Input stream to read messages from (default: std::cin).
     * @param output   Output stream to write messages to (default: std::cout).
     *
     * @note The input and output streams must outlive the transport. Once a
     * read has started, destruction waits for the blocking input operation to
     * finish. Because a generic std::istream cannot be cancelled, callers
     * using a blocking custom stream must make it return EOF before destroying
     * the transport.
     *
     * @note The output stream is written on a thread of the transport's own, so
     * a peer that stops reading cannot stop the executor. A write to a closed
     * pipe fails instead of raising SIGPIPE. On macOS, which raises SIGPIPE on
     * the whole process rather than the writing thread, that holds for the
     * process's standard output; a custom stream writing to a pipe there can
     * still raise it.
     *
     * @note std::cin and std::cout with their original buffers stand for the
     * process's standard descriptors, which the transport then reads and writes
     * directly: the C library holds a lock for the whole of a blocked read or
     * write, and exit() would wait for it. So anything an application read ahead
     * into std::cin stays there, and close() ends a wait for input. Destruction
     * waits one second for a write that a stalled peer is blocking and then
     * leaves it to finish on its own.
     */
    explicit StdioTransport(const Executor& executor, std::istream& input = std::cin,
                            std::ostream& output = std::cout);

    /**
     * @brief Construct a StdioTransport that owns the process's standard output.
     *
     * Duplicates the current standard output onto a private descriptor, writes
     * the protocol there, and points the process's standard output at standard
     * error, so anything the application writes to stdout (std::cout, printf, a
     * logging library's default sink) lands on stderr instead of in the message
     * stream. With standard error closed, stdout points at the null device
     * instead. The original standard output is restored when the transport is
     * destroyed.
     *
     * @param executor The executor to use for async operations.
     * @param input    Input stream to read messages from (default: std::cin).
     *
     * @return The transport. It must be destroyed before the process relies on
     * stdout again.
     *
     * @throws TransportError if standard output cannot be duplicated or
     * redirected, or if another StdioTransport in this process already owns it.
     *
     * @note This changes process-global state, so construct the transport
     * during start-up, before other threads write to stdout, and keep at most
     * one owning transport alive at a time. On Windows the redirect covers the
     * C runtime (std::cout, printf, fwrite); code writing directly to the
     * Win32 STD_OUTPUT_HANDLE is not covered.
     *
     * @note Standard error is used as it is. If the process was launched with
     * standard error sent to the same place as standard output (for example
     * `server 2>&1`), stray stdout output still reaches the protocol stream,
     * and so does anything written to stderr.
     */
    static std::unique_ptr<StdioTransport> create_owning_stdout(const Executor& executor,
                                                                std::istream& input = std::cin);

    ~StdioTransport() override;

    StdioTransport(const StdioTransport&) = delete;
    StdioTransport& operator=(const StdioTransport&) = delete;
    StdioTransport(StdioTransport&&) = delete;
    StdioTransport& operator=(StdioTransport&&) = delete;

    /**
     * @brief Read the next newline-delimited message from the input stream.
     *
     * At most one read may be outstanding at a time. A concurrent read
     * completes with std::logic_error.
     *
     * Throws std::runtime_error if the transport is closed or the input stream
     * reaches EOF.
     */
    Task<std::string> read_message() override;

    /**
     * @brief Write a message followed by a newline to the output stream.
     *
     * Concurrent calls are safe.
     *
     * @param message The message to write.
     * @throws std::invalid_argument If @p message contains a newline, which would split it on the
     *         wire.
     * @throws TransportError TransportError::Kind::eClosed when the transport is closed. A write
     *         that fails closes it, so it fails with eClosed too.
     */
    Task<void> write_message(std::string_view message) override;

    /**
     * @brief Close the transport. Safe to call multiple times.
     *
     * Wakes the asynchronous reader, but cannot interrupt a blocking operation
     * inside the supplied std::istream.
     */
    void close() override;

    /**
     * @brief Set the longest input line the transport accepts, in bytes.
     *
     * A longer line fails the read and ends the input, so a peer cannot grow memory by never
     * sending a newline. The default is 16 MiB, the limit of the WebSocket transports. Call it
     * before the first read.
     */
    void set_max_message_bytes(std::size_t bytes);

    /**
     * @brief This transport, which Server::run() serves as a StdioTransport.
     */
    StdioTransport* stdio_transport() noexcept override { return this; }

   private:
    struct OwnStdoutTag {};
    StdioTransport(const Executor& executor, std::istream& input, OwnStdoutTag /*tag*/);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mcp
