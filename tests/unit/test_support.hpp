#pragma once

#include <catch2/catch_all.hpp>

#include <cppfrontier/options.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#define CPPFRONTIER_POSIX_PROCESS 1
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#else
#define CPPFRONTIER_POSIX_PROCESS 0
#endif

namespace test_support {

// The processor seconds a call of `small` and of `large` takes, for a
// `[scaling]` test's ratio: of each the least of five samples, taken in turn
// so that a change in the machine's load slows both, and each the average of
// as many calls as take 20 ms, beyond the timer's resolution.
template<class Small, class Large>
auto least_seconds(Small small, Large large) -> std::pair<double, double> {
    const auto sample = [](auto& run) {
        const auto start = std::clock();
        auto calls = 0;
        auto elapsed = 0.0;
        do {
            run();
            ++calls;
            elapsed = static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
        } while (elapsed < 0.02);
        return elapsed / calls;
    };
    auto least = std::pair{sample(small), sample(large)};
    for (auto round = 1; round < 5; ++round) {
        least.first = std::min(least.first, sample(small));
        least.second = std::min(least.second, sample(large));
    }
    return least;
}

// `options` that read each `.h2` header from `headers` by its file name, or
// as an empty header when it is not there.
inline auto with_headers(cppfrontier::translation_options options = {},
                         std::map<std::string, std::string> headers = {})
    -> cppfrontier::translation_options {
    options.read_file = [headers = std::move(headers)](const std::string& path)
        -> std::optional<std::string> {
        const auto name = std::filesystem::path{path}.filename().string();
        if (const auto found = headers.find(name); found != headers.end()) return found->second;
        return name.ends_with(".h2") ? std::optional<std::string>{""} : std::nullopt;
    };
    return options;
}

// A new directory under the temporary directory, unique to this test, so
// concurrent test runs (`ctest -j`) do not share files. It is removed with its
// contents when it goes out of scope.
struct scratch_dir final : std::filesystem::path {
    explicit scratch_dir(std::string_view name) {
#if CPPFRONTIER_POSIX_PROCESS
        const auto pattern = (std::filesystem::temp_directory_path() / (std::string{name} + "-XXXXXX")).string();
        auto buffer = std::vector<char>{pattern.begin(), pattern.end()};
        buffer.push_back('\0');
        REQUIRE(::mkdtemp(buffer.data()) != nullptr);
        assign(buffer.data());
#else
        assign(std::filesystem::temp_directory_path() / (std::string{name} + "-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())));
        std::filesystem::create_directories(*this);
#endif
    }
    ~scratch_dir() {
        std::error_code ignored;
        std::filesystem::remove_all(*this, ignored);
    }
    scratch_dir(const scratch_dir&) = delete;
    auto operator=(const scratch_dir&) -> scratch_dir& = delete;
};

inline auto read_file(const std::filesystem::path& path) -> std::string {
    auto input = std::ifstream{path, std::ios::binary};
    auto buffer = std::ostringstream{};
    buffer << input.rdbuf();
    return buffer.str();
}

inline auto write_file(const std::filesystem::path& path, std::string_view text) -> void {
    auto output = std::ofstream{path, std::ios::binary | std::ios::trunc};
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(output.good());
}

// The line of a compiler's output that holds its first error at or after
// `from`, which any compiler's wording of it holds.
inline auto first_error_line(const std::string& output, std::size_t from = 0) -> std::string {
    const auto at = output.find("error:", from);
    if (at == std::string::npos) return {};
    return output.substr(at, output.find('\n', at) - at);
}

struct process_result final {
    int exit_status = -1;
    bool timed_out = false;
    std::string output;
};

#if CPPFRONTIER_POSIX_PROCESS
struct temp_file final {
    std::filesystem::path path;

    temp_file(const std::filesystem::path& directory, const char* prefix) {
        const auto pattern = (directory / (std::string{prefix} + "-XXXXXX")).string();
        auto pattern_buffer = std::vector<char>{pattern.begin(), pattern.end()};
        pattern_buffer.push_back('\0');
        const auto descriptor = ::mkstemp(pattern_buffer.data());
        REQUIRE(descriptor != -1);
        ::close(descriptor);
        path = pattern_buffer.data();
    }

    ~temp_file() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }

    temp_file(const temp_file&) = delete;
    auto operator=(const temp_file&) -> temp_file& = delete;
};

// `arguments` with a precompiled header of CPPFRONTIER_PCH_DIR (see tools/pch.sh)
// ahead of the other include directories, as pch_flags chooses it there: for a
// compilation by CPPFRONTIER_GXX with only -std=c++23, -I, -o and -fsyntax-only, of
// .cpp files whose first line other than a #line directive includes the same
// header, when its .gch is newer than every runtime header.
inline auto with_precompiled_header(const std::vector<std::string>& arguments)
    -> std::vector<std::string> {
    namespace fs = std::filesystem;
    const char* replaced = std::getenv("CPPFRONTIER_TEST_CXX");
    if (std::string_view{CPPFRONTIER_PCH_DIR}.empty() || (replaced && *replaced) ||
        arguments.empty() || arguments.front() != CPPFRONTIER_GXX) {
        return arguments;
    }
    auto standard = false;
    auto header = std::string{};
    for (auto i = std::size_t{1}; i < arguments.size(); ++i) {
        const auto& argument = arguments[i];
        if (argument == "-std=c++23") standard = true;
        else if (argument == "-I" || argument == "-o") ++i;
        else if (argument == "-fsyntax-only" || argument.starts_with("-I")) {}
        else if (!argument.ends_with(".cpp")) return arguments;
        else {
            auto input = std::ifstream{argument};
            auto line = std::string{};
            while (std::getline(input, line) && (line.empty() || line.starts_with("#line "))) {}
            constexpr auto prefix = std::string_view{"#include "};
            const auto quoted = line.size() > prefix.size() + 2 && line.starts_with(prefix) &&
                ((line[prefix.size()] == '"' && line.back() == '"') ||
                 (line[prefix.size()] == '<' && line.back() == '>'));
            if (!quoted) return arguments;
            const auto name = line.substr(prefix.size() + 1, line.size() - prefix.size() - 2);
            if (name.find_first_of("\"<>/") != std::string::npos || (!header.empty() && name != header)) {
                return arguments;
            }
            header = name;
        }
    }
    const auto directory = fs::path{CPPFRONTIER_PCH_DIR} / "c++23" / header;
    const auto gch = directory / (header + ".gch");
    std::error_code error;
    if (!standard || header.empty() || !fs::exists(gch, error)) return arguments;
    const auto built = fs::last_write_time(gch, error);
    for (const auto& entry : fs::directory_iterator{CPPFRONTIER_RUNTIME_INCLUDE, error}) {
        if (entry.path().extension() == ".h" && entry.last_write_time(error) >= built) return arguments;
    }
    auto result = arguments;
    result.insert(result.begin() + 1, {"-I" + directory.string(), "-Winvalid-pch"});
    return result;
}

inline auto launch(const std::vector<std::string>& given_arguments, const std::filesystem::path& output_path)
    -> ::pid_t {
    const auto arguments = with_precompiled_header(given_arguments);
    const auto output_descriptor = ::open(output_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    REQUIRE(output_descriptor != -1);

    const auto child = ::fork();
    REQUIRE(child != -1);
    if (child == 0) {
        ::dup2(output_descriptor, STDOUT_FILENO);
        ::dup2(output_descriptor, STDERR_FILENO);
        ::close(output_descriptor);

        auto executable = std::vector<char*>{};
        executable.reserve(arguments.size() + 1);
        for (const auto& argument : arguments) {
            executable.push_back(const_cast<char*>(argument.c_str()));
        }
        executable.push_back(nullptr);
        // tools/strict-compile.sh --unit replaces the compiler with a wrapper that adds flags.
        const char* compiler = std::getenv("CPPFRONTIER_TEST_CXX");
        if (compiler && *compiler && arguments.front() == CPPFRONTIER_GXX) {
            executable.front() = const_cast<char*>(compiler);
        }
        ::execvp(executable.front(), executable.data());
        ::_exit(127);
    }

    ::close(output_descriptor);
    return child;
}

inline auto wait_for_process(::pid_t child, std::chrono::milliseconds timeout) -> std::pair<int, bool> {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    auto status = 0;
    for (;;) {
        const auto waited = ::waitpid(child, &status, WNOHANG);
        if (waited == -1) FAIL("waitpid failed");
        if (waited == child) return {status, false};
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(child, SIGKILL);
            ::waitpid(child, &status, 0);
            return {status, true};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
}

inline auto run_process(const std::vector<std::string>& arguments, const std::filesystem::path& scratch,
                        std::chrono::milliseconds timeout) -> process_result {
    const auto output = temp_file{scratch, "process-output"};
    const auto& output_path = output.path;
    const auto child = launch(arguments, output_path);
    const auto [status, timed_out] = wait_for_process(child, timeout);
    auto result = process_result{};
    result.timed_out = timed_out;
    if (WIFEXITED(status)) result.exit_status = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) result.exit_status = 128 + WTERMSIG(status);
    result.output = read_file(output_path);
    return result;
}
#endif

}
