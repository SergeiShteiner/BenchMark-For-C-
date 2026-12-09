#pragma once

#include "../runtime/ProcessRunner.hpp"

#include <cstddef>
#include <optional>

struct BuildConfig
{
    std::filesystem::path compiler;
    std::vector<std::filesystem::path> sources;
    std::filesystem::path workingDirectory = L".";
    std::filesystem::path objectDirectory = L"build/obj";
    std::filesystem::path output;
    std::vector<std::wstring> compileFlags;
    std::vector<std::wstring> linkFlags;
};

enum class BuildStatus
{
    Failed,
    Success,
    Cancelled
};

struct CompilationResult
{
    std::filesystem::path source;
    std::filesystem::path object;
    RunResult process;
};

struct BuildResult
{
    BuildStatus status = BuildStatus::Failed;
    std::vector<CompilationResult> compilations;
    std::optional<RunResult> linking;
    std::size_t compiledCount = 0;
    double elapsedMs = 0.0;
    double compilationMs = 0.0;
    std::string error;
};

enum class BuildPhase
{
    Compile,
    Link
};

struct BuildStep
{
    BuildPhase phase;
    std::size_t number;
    std::size_t total;
    std::filesystem::path source;
};

struct BuildCallbacks
{
    ProcessCallbacks process{};
    std::function<void(const BuildStep&, const RunResult*)> onStep{};
};

class GccCompiler
{
public:
    BuildResult build(const BuildConfig& config, const BuildCallbacks& callbacks = {},
                      std::stop_token stop = {});
};
