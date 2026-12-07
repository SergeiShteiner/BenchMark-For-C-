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
        std::fputs("Usage: BuildScope.exe <executable> [arguments...]\n", stderr);
        return 1;
    }

    ProcessConfig config;

    config.executable =
        std::filesystem::absolute(argv[1]);

    config.workingDirectory =
        config.executable.parent_path();

    for (int i = 2; i < argc; ++i)
    {
        config.arguments.emplace_back(argv[i]);
    }

    // Text mode would translate LF bytes already supplied by the child.
    if (_setmode(_fileno(stdout), _O_BINARY) == -1 ||
        _setmode(_fileno(stderr), _O_BINARY) == -1)
    {
        std::fputs("Could not switch console streams to binary mode.\r\n", stderr);
        return 1;
    }

    std::mutex outputMutex;
    bool stdoutNeedsNewline = false;
    bool stderrNeedsNewline = false;
    const auto write = [&](std::FILE* stream, std::string_view bytes, bool& needsNewline) {
        std::lock_guard lock(outputMutex);
        if (std::fwrite(bytes.data(), 1, bytes.size(), stream) != bytes.size() ||
            std::fflush(stream) != 0)
            throw std::runtime_error("Could not forward child output");

        needsNewline = bytes.back() != '\n';
    };

    ProcessCallbacks callbacks{
        [&](std::string_view bytes) { write(stdout, bytes, stdoutNeedsNewline); },
        [&](std::string_view bytes) { write(stderr, bytes, stderrNeedsNewline); }
    };
    std::stop_source stop;
    if (isConsole(STD_INPUT_HANDLE))
    {
        const bool liveStatus = isConsole(STD_ERROR_HANDLE);
        const bool stdoutIsConsole = liveStatus && isConsole(STD_OUTPUT_HANDLE);
        const auto atConsoleLineBoundary = [&stdoutNeedsNewline, &stderrNeedsNewline, stdoutIsConsole] {
            return !stderrNeedsNewline && (!stdoutIsConsole || !stdoutNeedsNewline);
        };
        if (liveStatus)
        {
            std::fputs("[BuildScope] Press Q to force stop.\r\n", stderr);
            std::fflush(stderr);
            callbacks.onStateChanged = [&, atConsoleLineBoundary](const ProcessSnapshot& snapshot) {
                if (snapshot.state != ProcessState::Running)
                    return;
                std::unique_lock lock(outputMutex, std::try_to_lock);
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
            // Check input before locking output. A reader can be stalled in
            // the sink, but that must not prevent the controller from taking Q.
            for (int keys = 0; keys < 16 && _kbhit(); ++keys)
            {
                const int key = _getch();
                if (key == 'q' || key == 'Q')
                {
                    stop.request_stop();
                    return;
                }
                // Skip the scan code of an extended key as part of the pair.
                if (key == 0 || key == 0xe0)
                    _getch();
            }

            if (!liveStatus)
                return;
            const auto ms = static_cast<unsigned long long>(snapshot.elapsedMs);
            const auto seconds = ms / 1000;
            if (seconds == displayedSeconds)
                return;

            // Skip a sample if an output write is in flight or the child
            // has left a partial line visible on the console.
            std::unique_lock lock(outputMutex, std::try_to_lock);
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
        // The readers are joined. Keep the report readable after a partial line.
        if (stdoutNeedsNewline)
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

    if (stderrNeedsNewline &&
        (result.state == ProcessState::Failed || result.stdoutMayBeIncomplete ||
         result.stderrMayBeIncomplete || result.errorCode != 0))
        std::fputs("\r\n", stderr);
    if (result.state == ProcessState::Failed)
        std::fputs("[BuildScope] Status: Failed\r\n", stderr);
    if (result.stdoutMayBeIncomplete)
        std::fputs("Warning: stdout remained open after the child exited.\r\n", stderr);
    if (result.stderrMayBeIncomplete)
        std::fputs("Warning: stderr remained open after the child exited.\r\n", stderr);
    if (result.errorCode != 0)
        std::fprintf(stderr, "%ls failed. Error: %u\r\n", result.errorOperation.c_str(),
                     static_cast<unsigned>(result.errorCode));

    return result.completed && result.errorCode == 0 ? 0 : 1;
}
