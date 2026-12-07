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
    bool completed = false;

    std::uint32_t pid = 0;
    std::uint32_t threadId = 0;
    std::uint32_t exitCode = 0;

    double elapsedMs = 0.0;

    std::uint32_t errorCode = 0;
    std::wstring errorOperation;

    bool stdoutMayBeIncomplete = false;
    bool stderrMayBeIncomplete = false;

    ProcessState state = ProcessState::Idle;
    ResourceSummary resources{};
};

struct ProcessCallbacks{
    std::function<void(std::string_view)> onStdout;
    std::function<void(std::string_view)> onStderr;

    std::function<void(const ProcessSnapshot&)> onStateChanged{};
    std::function<void(const ProcessSnapshot&)> onUpdate{};
};

class ProcessRunner{
public:
    RunResult run(const ProcessConfig& config, const ProcessCallbacks& callbacks = {},
                  std::stop_token stop = {});
};
