#include "build/GccCompiler.hpp"
#include "runtime/ProcessRunner.hpp"

#include <array>
#include <conio.h>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <mutex>
#include <stdexcept>
#include <windows.h>

namespace
{
constexpr double bytesPerMiB = 1048576.0;

bool isConsole(DWORD standardHandle)
{
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(standardHandle), &mode) != FALSE;
}

struct ConsoleOutput
{
    std::mutex mutex;
    bool stdoutNeedsNewline = false;
    bool stderrNeedsNewline = false;

    ProcessCallbacks callbacks()
    {
        return {
            [this](std::string_view bytes) { write(stdout, bytes, stdoutNeedsNewline); },
            [this](std::string_view bytes) { write(stderr, bytes, stderrNeedsNewline); }
        };
    }

    void finishLines()
    {
        if (stdoutNeedsNewline)
            std::fputs("\r\n", stdout);
        if (stderrNeedsNewline)
            std::fputs("\r\n", stderr);
        stdoutNeedsNewline = false;
        stderrNeedsNewline = false;
    }

private:
    void write(std::FILE* stream, std::string_view bytes, bool& needsNewline)
    {
        std::lock_guard lock(mutex);
        if (std::fwrite(bytes.data(), 1, bytes.size(), stream) != bytes.size() ||
            std::fflush(stream) != 0)
            throw std::runtime_error("Could not forward child output");
        needsNewline = bytes.back() != '\n';
    }
};

void pollStopKey(std::stop_source& stop)
{
    for (int keys = 0; keys < 16 && _kbhit(); ++keys)
    {
        const int key = _getch();
        if (key == 'q' || key == 'Q')
        {
            stop.request_stop();
            return;
        }
        if (key == 0 || key == 0xe0)
            _getch();
    }
}

void printUsage(std::FILE* stream)
{
    std::fputs("Usage: BuildScope.exe [run] <executable> [arguments...]\n"
               "       BuildScope.exe build --compiler <g++.exe> -o <output.exe>\n"
               "           [--project-dir <dir>] [--object-dir <dir>]\n"
               "           [--cflag <arg>]... [--ldflag <arg>]... -- <source.cpp>...\n",
               stream);
}

bool parseBuildOptions(int argc, wchar_t* argv[], BuildConfig& config)
{
    for (int i = 2; i < argc; ++i)
    {
        const std::wstring_view option = argv[i];
        if (option == L"--")
        {
            for (++i; i < argc; ++i)
                config.sources.emplace_back(argv[i]);
            break;
        }
        if (i + 1 == argc)
            return false;
        const auto* value = argv[++i];
        if (option == L"--compiler")
            config.compiler = value;
        else if (option == L"-o")
            config.output = value;
        else if (option == L"--project-dir")
            config.workingDirectory = value;
        else if (option == L"--object-dir")
            config.objectDirectory = value;
        else if (option == L"--cflag")
            config.compileFlags.emplace_back(value);
        else if (option == L"--ldflag")
            config.linkFlags.emplace_back(value);
        else
            return false;
    }
    return !config.compiler.empty() && !config.output.empty() && !config.sources.empty();
}

std::string displayPath(const std::filesystem::path& path)
{
    const auto utf8 = path.generic_u8string();
    return {utf8.begin(), utf8.end()};
}

void reportProcessErrors(const RunResult& result)
{
    if (result.stdoutMayBeIncomplete)
        std::fputs("Warning: stdout remained open after the child exited.\r\n", stderr);
    if (result.stderrMayBeIncomplete)
        std::fputs("Warning: stderr remained open after the child exited.\r\n", stderr);
    if (result.errorCode != 0)
        std::fprintf(stderr, "%ls failed. Error: %u\r\n", result.errorOperation.c_str(),
                     static_cast<unsigned>(result.errorCode));
}

int runBuild(const BuildConfig& config, ConsoleOutput& output)
{
    std::stop_source stop;
    const bool interactive = isConsole(STD_INPUT_HANDLE);
    BuildCallbacks callbacks;
    callbacks.process = output.callbacks();
    if (interactive)
    {
        if (isConsole(STD_ERROR_HANDLE))
            std::fputs("[BuildScope] Press Q to cancel the build.\r\n", stderr);
        callbacks.process.onUpdate = [&](const ProcessSnapshot&) { pollStopKey(stop); };
    }
    callbacks.onStep = [&](const BuildStep& step, const RunResult* process) {
        if (interactive)
            pollStopKey(stop);
        if (!process)
        {
            if (stop.stop_requested())
                return;
            if (step.phase == BuildPhase::Compile)
                std::printf("[%zu/%zu] Compiling %s ...\r\n", step.number, step.total,
                            displayPath(step.source).c_str());
            else
                std::fputs("Linking ...\r\n", stdout);
        }
        else
        {
            output.finishLines();
            if (process->completed)
                std::printf("  %.3f ms (exit code %u)\r\n", process->elapsedMs,
                            static_cast<unsigned>(process->exitCode));
            else
                std::fputs("  Process did not complete.\r\n", stdout);
            reportProcessErrors(*process);
        }
        std::fflush(stdout);
    };

    GccCompiler compiler;
    const auto result = compiler.build(config, callbacks, stop.get_token());
    if (!result.error.empty())
        std::fprintf(stderr, "Build error: %s\r\n", result.error.c_str());

    std::printf("\r\nBuild time: %.3f ms\r\nSummed compilation time: %.3f ms\r\n",
                result.elapsedMs, result.compilationMs);
    if (result.linking && result.linking->pid != 0)
        std::printf("Linking time: %.3f ms\r\n", result.linking->elapsedMs);
    else
        std::fputs("Linking time: N/A\r\n", stdout);
    std::printf("Compiled files: %zu/%zu\r\n", result.compiledCount, config.sources.size());
    switch (result.status)
    {
    case BuildStatus::Success:
        std::fputs("Status: Success\r\n", stdout);
        return 0;
    case BuildStatus::Cancelled:
        std::fputs("Status: Cancelled\r\n", stdout);
        return 2;
    case BuildStatus::Failed:
        std::fputs("Status: Failed\r\n", stdout);
        return 1;
    }
    return 1;
}

template<typename Group, typename Value>
std::optional<Value> metric(const std::optional<Group>& group, Value Group::* field)
{
    if (group)
        return (*group).*field;
    return std::nullopt;
}

std::array<char, 48> formatMetric(std::optional<double> value, const char* format, double divisor = 1.0)
{
    std::array<char, 48> buffer{};
    if (value)
        std::snprintf(buffer.data(), buffer.size(), format, *value / divisor);
    else
        std::snprintf(buffer.data(), buffer.size(), "N/A");
    return buffer;
}

void reportMetric(const char* label, std::optional<double> value, const char* format, double divisor = 1.0)
{
    std::printf("  %-26s %s\r\n", label, formatMetric(value, format, divisor).data());
}

void reportCount(const char* label, std::optional<std::uint64_t> count)
{
    if (count)
        std::printf("  %-26s %llu\r\n", label, static_cast<unsigned long long>(*count));
    else
        std::printf("  %-26s N/A\r\n", label);
}

void reportResources(const ResourceSummary& resources)
{
    std::fputs("\r\nCPU\r\n", stdout);
    if (resources.cpuSource == CounterSource::LastSample)
        std::fputs("  Final CPU counters unavailable. Showing last successful sample.\r\n", stdout);
    reportMetric("User time:", metric(resources.cpuTimes, &CpuTimes::userMs), "%.1f ms");
    reportMetric("Kernel time:", metric(resources.cpuTimes, &CpuTimes::kernelMs), "%.1f ms");
    reportMetric("Total CPU time:", metric(resources.cpuTimes, &CpuTimes::totalMs), "%.1f ms");
    reportMetric("Average CPU (core):", metric(resources.averageCpuUsage, &CpuUsage::corePercent), "%.1f %%");
    reportMetric("Average CPU (total):",
                 resources.averageCpuUsage ? resources.averageCpuUsage->totalPercent : std::nullopt, "%.1f %%");
    reportMetric("Max sampled CPU (core):", metric(resources.maxSampledCpuUsage, &CpuUsage::corePercent), "%.1f %%");
    reportMetric("Max sampled CPU (total):",
                 resources.maxSampledCpuUsage ? resources.maxSampledCpuUsage->totalPercent : std::nullopt, "%.1f %%");
    reportCount("Logical processors:", resources.logicalProcessorCount);

    const auto& memory = resources.memory;
    std::fputs("\r\nMemory\r\n", stdout);
    if (memory.peakAndFaultsSource == CounterSource::LastSample)
        std::fputs("  Final memory unavailable. Peak and page faults are from the last successful sample.\r\n", stdout);
    reportMetric("Peak Working Set (OS):", memory.peakWorkingSetBytes, "%.1f MiB", bytesPerMiB);
    reportMetric("Last live Working Set:", memory.lastWorkingSetBytes, "%.1f MiB", bytesPerMiB);
    reportMetric("Last live private commit:", memory.lastPrivateUsageBytes, "%.1f MiB", bytesPerMiB);
    reportMetric("Max observed private:", memory.maxObservedPrivateUsageBytes, "%.1f MiB", bytesPerMiB);
    reportCount("Page faults:", memory.pageFaultCount);

    std::fputs("\r\nI/O (OS-accounted)\r\n", stdout);
    if (resources.ioSource == CounterSource::LastSample)
        std::fputs("  Final I/O counters unavailable. Showing last successful sample.\r\n", stdout);
    reportMetric("Total read:", metric(resources.io, &IoCounters::readBytes), "%.3f MiB", bytesPerMiB);
    reportMetric("Total write:", metric(resources.io, &IoCounters::writeBytes), "%.3f MiB", bytesPerMiB);
    reportMetric("Total other:", metric(resources.io, &IoCounters::otherBytes), "%.3f MiB", bytesPerMiB);
    reportCount("Read operations:", metric(resources.io, &IoCounters::readOperations));
    reportCount("Write operations:", metric(resources.io, &IoCounters::writeOperations));
    reportCount("Other operations:", metric(resources.io, &IoCounters::otherOperations));
    reportMetric("Average read rate:", metric(resources.averageIoRates, &IoRates::readBytesPerSecond),
                 "%.3f MiB/s", bytesPerMiB);
    reportMetric("Average write rate:", metric(resources.averageIoRates, &IoRates::writeBytesPerSecond),
                 "%.3f MiB/s", bytesPerMiB);

    for (const auto* error : {&resources.errors.cpu, &resources.errors.memory,
                              &resources.errors.io, &resources.errors.processorCount})
    {
        if (*error)
            std::printf("  Last monitoring error: %s (%u)\r\n", (*error)->operation,
                        static_cast<unsigned>((*error)->code));
    }
}
}

int wmain(int argc, wchar_t* argv[])
{
    if (argc < 2)
    {
        printUsage(stderr);
        return 1;
    }

    const std::wstring_view mode = argv[1];
    if (mode == L"--help")
    {
        printUsage(stdout);
        return 0;
    }

    if (_setmode(_fileno(stdout), _O_BINARY) == -1 ||
        _setmode(_fileno(stderr), _O_BINARY) == -1)
    {
        std::fputs("Could not switch console streams to binary mode.\r\n", stderr);
        return 1;
    }

    ConsoleOutput output;
    if (mode == L"build")
    {
        BuildConfig config;
        if (!parseBuildOptions(argc, argv, config))
        {
            printUsage(stderr);
            return 1;
        }
        return runBuild(config, output);
    }

    const int executableIndex = mode == L"run" ? 2 : 1;
    if (executableIndex == argc)
    {
        printUsage(stderr);
        return 1;
    }
    ProcessConfig config;
    config.executable = std::filesystem::absolute(argv[executableIndex]);
    config.workingDirectory = config.executable.parent_path();
    for (int i = executableIndex + 1; i < argc; ++i)
        config.arguments.emplace_back(argv[i]);

    auto callbacks = output.callbacks();
    std::stop_source stop;
    if (isConsole(STD_INPUT_HANDLE))
    {
        const bool liveStatus = isConsole(STD_ERROR_HANDLE);
        const bool stdoutIsConsole = liveStatus && isConsole(STD_OUTPUT_HANDLE);
        const auto atConsoleLineBoundary = [&output, stdoutIsConsole] {
            return !output.stderrNeedsNewline && (!stdoutIsConsole || !output.stdoutNeedsNewline);
        };
        if (liveStatus)
        {
            std::fputs("[BuildScope] Press Q to force stop.\r\n", stderr);
            std::fflush(stderr);
            callbacks.onStateChanged = [&, atConsoleLineBoundary](const ProcessSnapshot& snapshot) {
                if (snapshot.state != ProcessState::Running)
                    return;
                std::unique_lock lock(output.mutex, std::try_to_lock);
                if (lock.owns_lock() && atConsoleLineBoundary())
                {
                    std::fprintf(stderr, "[BuildScope] PID: %u\r\n[BuildScope] Status: Running\r\n",
                                 static_cast<unsigned>(snapshot.pid));
                    std::fflush(stderr);
                }
            };
        }
        callbacks.onUpdate = [&, atConsoleLineBoundary, liveStatus, displayedSeconds = 0ULL]
                             (const ProcessSnapshot& snapshot) mutable {
            pollStopKey(stop);
            if (stop.stop_requested() || !liveStatus)
                return;
            const auto ms = static_cast<unsigned long long>(snapshot.elapsedMs);
            const auto seconds = ms / 1000;
            if (seconds == displayedSeconds)
                return;

            std::unique_lock lock(output.mutex, std::try_to_lock);
            if (!lock.owns_lock() || !atConsoleLineBoundary())
                return;

            std::fprintf(stderr, "[BuildScope] Elapsed: %02llu:%02llu:%02llu.%03llu\r\n",
                         seconds / 3600, seconds / 60 % 60, seconds % 60, ms % 1000);
            const auto& resources = snapshot.resources;
            std::fprintf(stderr, "[BuildScope] CPU: %s core / %s total | RAM: %s (peak %s) | I/O: read %s / write %s\r\n",
                         formatMetric(metric(resources.cpuUsage, &CpuUsage::corePercent), "%.1f%%").data(),
                         formatMetric(resources.cpuUsage ? resources.cpuUsage->totalPercent : std::nullopt,
                                      "%.1f%%").data(),
                         formatMetric(metric(resources.memory, &MemoryCounters::workingSetBytes),
                                      "%.1f MiB", bytesPerMiB).data(),
                         formatMetric(metric(resources.memory, &MemoryCounters::peakWorkingSetBytes),
                                      "%.1f MiB", bytesPerMiB).data(),
                         formatMetric(metric(resources.ioRates, &IoRates::readBytesPerSecond),
                                      "%.2f MiB/s", bytesPerMiB).data(),
                         formatMetric(metric(resources.ioRates, &IoRates::writeBytesPerSecond),
                                      "%.2f MiB/s", bytesPerMiB).data());
            std::fflush(stderr);
            displayedSeconds = seconds;
        };
    }

    ProcessRunner runner;
    const RunResult result = runner.run(config, callbacks, stop.get_token());

    if (result.completed)
    {
        if (output.stdoutNeedsNewline)
            std::fputs("\r\n", stdout);
        std::printf("[BuildScope] Status: %s\r\n",
                    result.state == ProcessState::Stopped ? "Stopped" : "Finished");
        if (result.state == ProcessState::Stopped)
            std::fputs("[BuildScope] Output files may be incomplete.\r\n", stdout);
        std::printf("Child PID: %u\r\n", static_cast<unsigned>(result.pid));
        std::printf("Child thread ID: %u\r\n", static_cast<unsigned>(result.threadId));
        std::printf("Execution time: %.6g ms\r\n", result.elapsedMs);
        std::printf("Exit code: %u\r\n", static_cast<unsigned>(result.exitCode));
        reportResources(result.resources);
    }

    if (output.stderrNeedsNewline &&
        (result.state == ProcessState::Failed || result.stdoutMayBeIncomplete ||
         result.stderrMayBeIncomplete || result.errorCode != 0))
        std::fputs("\r\n", stderr);
    if (result.state == ProcessState::Failed)
        std::fputs("[BuildScope] Status: Failed\r\n", stderr);
    reportProcessErrors(result);

    return result.completed && result.errorCode == 0 ? 0 : 1;
}
