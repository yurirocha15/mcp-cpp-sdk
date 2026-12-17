#pragma once

#if !defined(_WIN32)

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

// NOLINTNEXTLINE(readability-redundant-declaration): <unistd.h> declares it only on some systems.
extern char** environ;

namespace mcp_test {

/// A process that start_test_child() started, and the pipes to its standard input and output.
struct TestChild {
    pid_t pid = -1;
    int input = -1;
    int output = -1;
};

namespace test_child_detail {

inline constexpr const char* g_variable = "MCP_TEST_CHILD";
/// Where a new run finds the pipes until enter_test_child() puts them on its standard streams.
inline constexpr int g_input = 3;
inline constexpr int g_output = 4;

}  // namespace test_child_detail

/**
 * @brief Runs the current test again in a new process of this test binary, whose standard input
 *        and output are the returned pipes.
 *
 * @details The new run executes the test up to its first enter_test_child() call, the way gtest's
 * threadsafe death tests run. A forked copy of this process would instead inherit the locks and
 * waiters of the threads that earlier tests left running, such as those of Asio's system_context,
 * without the threads, and the destructors that std::exit() runs could wait for them forever.
 * Only the pipes connect the new run to this process: it makes its own copy of anything else the
 * test creates before enter_test_child().
 */
inline TestChild start_test_child() {
    int to_child[2];
    int from_child[2];
    if (::pipe(to_child) != 0 || ::pipe(from_child) != 0) {
        ADD_FAILURE() << "pipe() failed: " << std::strerror(errno);
        return {};
    }
    const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
    std::string program = ::testing::internal::GetArgvs().front();
    std::string filter = std::string("--gtest_filter=") + test->test_suite_name() + "." + test->name();
    // Built before fork(): until exec, the child may only call async-signal-safe functions. A
    // sharded run might not hold the test, so the shard variables are left out.
    std::vector<std::string> variables{std::string(test_child_detail::g_variable) + "=1"};
    for (char** variable = environ; *variable != nullptr; ++variable) {
        const std::string_view entry(*variable);
        if (!entry.starts_with("GTEST_TOTAL_SHARDS=") && !entry.starts_with("GTEST_SHARD_INDEX=")) {
            variables.emplace_back(entry);
        }
    }
    std::vector<char*> environment;
    environment.reserve(variables.size() + 1);
    for (auto& variable : variables) {
        environment.push_back(variable.data());
    }
    environment.push_back(nullptr);
    std::array<char*, 3> arguments{program.data(), filter.data(), nullptr};

    const pid_t pid = ::fork();
    if (pid == 0) {
        // Above any descriptor the pipes or /dev/null may take, then where the new run looks.
        const int input = ::fcntl(to_child[0], F_DUPFD, 10);
        const int output = ::fcntl(from_child[1], F_DUPFD, 10);
        for (const int descriptor : {to_child[0], to_child[1], from_child[0], from_child[1]}) {
            ::close(descriptor);
        }
        // The new run's own gtest report is not output of the child.
        const int null = ::open("/dev/null", O_WRONLY);
        if (input < 0 || output < 0 || null < 0 || ::dup2(null, STDOUT_FILENO) < 0) {
            ::_exit(126);
        }
        ::close(null);
        if (::dup2(input, test_child_detail::g_input) < 0 ||
            ::dup2(output, test_child_detail::g_output) < 0) {
            ::_exit(126);
        }
        ::close(input);
        ::close(output);
        ::execve(program.c_str(), arguments.data(), environment.data());
        ::_exit(127);
    }
    ::close(to_child[0]);
    ::close(from_child[1]);
    return {.pid = pid, .input = to_child[1], .output = from_child[0]};
}

/// In a run that start_test_child() started, puts the pipes to the test that started it on
/// standard input and output and returns true. In any other process, returns false.
inline bool enter_test_child() {
    if (std::getenv(test_child_detail::g_variable) == nullptr) {
        return false;
    }
    // What gtest has written so far goes to /dev/null, not to the test that reads the output.
    std::fflush(nullptr);
    if (::dup2(test_child_detail::g_input, STDIN_FILENO) < 0 ||
        ::dup2(test_child_detail::g_output, STDOUT_FILENO) < 0) {
        ::_exit(126);
    }
    ::close(test_child_detail::g_input);
    ::close(test_child_detail::g_output);
    return true;
}

}  // namespace mcp_test

#endif  // !defined(_WIN32)
