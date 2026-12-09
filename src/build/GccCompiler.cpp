#include "GccCompiler.hpp"

#include <chrono>

namespace
{
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

class BuildDirectory
{
public:
    explicit BuildDirectory(const fs::path& parent)
    {
        fs::create_directories(parent);
        const auto prefix = L"buildscope-" + std::to_wstring(Clock::now().time_since_epoch().count());
        for (std::size_t suffix = 0; ; ++suffix)
        {
            path = parent / (prefix + L"-" + std::to_wstring(suffix));
            if (fs::create_directory(path))
                break;
        }
    }

    ~BuildDirectory()
    {
        if (!keep)
        {
            std::error_code error;
            fs::remove_all(path, error);
        }
    }

    BuildDirectory(const BuildDirectory&) = delete;
    BuildDirectory& operator=(const BuildDirectory&) = delete;

    fs::path path;
    bool keep = false;
};

bool succeeded(const RunResult& result)
{
    return result.completed && result.state == ProcessState::Finished &&
           result.exitCode == 0 && result.errorCode == 0;
}
}

BuildResult GccCompiler::build(const BuildConfig& config, const BuildCallbacks& callbacks,
                              std::stop_token stop)
{
    const auto start = Clock::now();
    BuildResult result;

    const auto stopRequested = [&] {
        if (!stop.stop_requested())
            return false;
        result.status = BuildStatus::Cancelled;
        return true;
    };
    const auto reportStep = [&](const BuildStep& step, const RunResult* process = nullptr) {
        if (callbacks.onStep)
            callbacks.onStep(step, process);
    };
    const auto checkOperation = [&](const RunResult& process, const char* failure) {
        if (succeeded(process))
            return true;
        if (process.state == ProcessState::Stopped)
            result.status = BuildStatus::Cancelled;
        else
            result.error = failure;
        return false;
    };

    const auto performBuild = [&] {
        if (stopRequested())
            return;
        if (config.compiler.empty() || config.sources.empty() ||
            config.objectDirectory.empty() || config.output.filename().empty())
        {
            result.error = "A compiler path, sources, object directory, and output file are required.";
            return;
        }

        const auto project = fs::absolute(config.workingDirectory);
        if (!fs::is_directory(project))
        {
            result.error = "The project directory does not exist.";
            return;
        }

        const auto output = project / config.output;
        BuildDirectory objects(project / config.objectDirectory);
        ProcessRunner runner;
        ProcessConfig command;
        command.executable = fs::absolute(config.compiler);
        command.workingDirectory = project;
        result.compilations.reserve(config.sources.size());

        for (std::size_t i = 0; i < config.sources.size(); ++i)
        {
            if (stopRequested())
                return;

            const auto source = project / config.sources[i];
            const auto object = objects.path / (std::to_wstring(i + 1) + L"-" + source.stem().wstring() + L".o");
            command.arguments = config.compileFlags;
            command.arguments.insert(command.arguments.end(), {L"-c", source.wstring(), L"-o", object.wstring()});

            const BuildStep step{BuildPhase::Compile, i + 1, config.sources.size(), config.sources[i]};
            reportStep(step);
            if (stopRequested())
                return;

            auto& compilation = result.compilations.emplace_back(
                source, object, runner.run(command, callbacks.process, stop));
            result.compilationMs += compilation.process.elapsedMs;
            const bool compiled = checkOperation(compilation.process, "Compilation failed.");
            const bool objectCreated = compiled && fs::is_regular_file(object);
            if (objectCreated)
                ++result.compiledCount;
            reportStep(step, &compilation.process);

            if (!compiled)
                return;
            if (!objectCreated)
            {
                result.error = "The compiler exited successfully without creating the object file.";
                return;
            }
        }

        if (stopRequested())
            return;

        const BuildStep link{BuildPhase::Link, 0, config.sources.size(), {}};
        reportStep(link);
        if (stopRequested())
            return;

        BuildDirectory linkDirectory(output.parent_path());
        const auto linkedExe = linkDirectory.path / L"linked.exe";
        command.arguments.clear();
        for (const auto& compilation : result.compilations)
            command.arguments.push_back(compilation.object.wstring());
        command.arguments.insert(command.arguments.end(), config.linkFlags.begin(), config.linkFlags.end());
        command.arguments.insert(command.arguments.end(), {L"-o", linkedExe.wstring()});
        if (stopRequested())
            return;

        result.linking = runner.run(command, callbacks.process, stop);
        reportStep(link, &*result.linking);
        if (!checkOperation(*result.linking, "Linking failed.") || stopRequested())
            return;
        if (!fs::is_regular_file(linkedExe))
        {
            result.error = "The linker exited successfully without creating the executable.";
            return;
        }

        fs::rename(linkedExe, output);
        objects.keep = true;
        result.status = BuildStatus::Success;
    };

    try
    {
        performBuild();
    }
    catch (const std::exception& error)
    {
        result.error = error.what();
    }
    result.elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return result;
}
