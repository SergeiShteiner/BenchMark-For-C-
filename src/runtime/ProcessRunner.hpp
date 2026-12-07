#pragma once

#include "ResourceMetrics.hpp"

#include <filesystem>
#include <functional>
#include <stop_token>
#include <vector>
#include <string>
#include <string_view>
#include <cstdint>

struct ProcessConfig{
    std::filesystem::path executable;
    std::filesystem::path workingDirectory;
    std::vector<std::wstring> arguments;
};

enum class ProcessState
{
    Idle,
    Starting,
    Running,
    Stopping,
    Finished,
    Stopped,
    Failed
};

struct ProcessSnapshot
{
    ProcessState state = ProcessState::Idle;
    std::uint32_t pid = 0;
    std::uint32_t threadId = 0;
    double elapsedMs = 0.0;
    ResourceSnapshot resources{};
};

struct RunResult{
    // True when the child exited and its exit code and elapsed time were
    // collected, including a confirmed forced stop. Capture can report an
    // error separately. Optional resource counters do not affect completion.
    bool completed = false;

    std::uint32_t pid = 0;
    std::uint32_t threadId = 0;
    std::uint32_t exitCode = 0;

    double elapsedMs = 0.0;

    std::uint32_t errorCode = 0;
    std::wstring errorOperation;

    bool stdoutMayBeIncomplete = false;
    bool stderrMayBeIncomplete = false;

    // The process lifecycle outcome. Capture and notification errors are
    // reported separately and can accompany Finished or Stopped.
    ProcessState state = ProcessState::Idle;
    ResourceSummary resources{};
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

    // Both notifications run serially on the thread calling run(), possibly
    // concurrently with output callbacks. Snapshots can be copied to retain
    // them. Running announces the PID/TID, then onUpdate reports periodic
    // samples. After a child exits, its terminal state reports the frozen
    // time and available exit counters once the readers have joined.
    // A throwing notification is disabled and reported, and monitoring
    // continues. Keep these callbacks unchanged and let them return promptly.
    std::function<void(const ProcessSnapshot&)> onStateChanged{};
    std::function<void(const ProcessSnapshot&)> onUpdate{};
};

class ProcessRunner{
public:
    // Pass a fresh stop token for each cancellable run. Stop requests are
    // thread-safe, sticky and observed after CreateProcessW succeeds, including
    // requests made during Starting. A forced stop uses ERROR_CANCELLED (1223).
    RunResult run(const ProcessConfig& config, const ProcessCallbacks& callbacks = {},
                  std::stop_token stop = {});
};
