#pragma once

#include <filesystem>
#include <functional>
#include <vector>
#include <string>
#include <string_view>
#include <cstdint>

struct ProcessConfig{
    std::filesystem::path executable;
    std::filesystem::path workingDirectory;
    std::vector<std::wstring> arguments;
};

struct RunResult{
    // True when the child exited and its metrics were collected. Capture can
    // still report an error through errorCode and errorOperation.
    bool completed = false;

    std::uint32_t pid = 0;
    std::uint32_t threadId = 0;
    std::uint32_t exitCode = 0;

    double elapsedMs = 0.0;

    std::uint32_t errorCode = 0;
    std::wstring errorOperation;

    bool stdoutMayBeIncomplete = false;
    bool stderrMayBeIncomplete = false;
};

struct ProcessCallbacks{
    // Each callback runs serially on its own reader thread. Callbacks for
    // different streams may run concurrently, so synchronize shared state.
    // Views contain raw bytes and are valid only until the callback returns.
    // Keep callbacks unchanged until run returns and let them return promptly.
    // A throwing callback is disabled and reported; its pipe is still drained.
    // An empty callback discards that stream while still draining the pipe.
    std::function<void(std::string_view)> onStdout;
    std::function<void(std::string_view)> onStderr;
};

class ProcessRunner{
public:
    RunResult run(const ProcessConfig& config, const ProcessCallbacks& callbacks = {});
};
