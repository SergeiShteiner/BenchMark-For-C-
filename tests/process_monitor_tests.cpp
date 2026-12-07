#include "../src/runtime/ProcessMonitor.hpp"
#include "../src/runtime/ProcessRunner.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <psapi.h>
#include <stdexcept>
#include <thread>

namespace
{
enum class MemoryFault
{
    None,
    Always,
    AtExit
};

// Link this test only with --wrap=K32GetProcessMemoryInfo. Production calls
// the Windows API directly, and CPU and I/O still query the actual child here.
thread_local MemoryFault memoryFault = MemoryFault::None;
}

extern "C" BOOL WINAPI __real_K32GetProcessMemoryInfo(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
extern "C" BOOL WINAPI __wrap_K32GetProcessMemoryInfo(HANDLE process, PPROCESS_MEMORY_COUNTERS memory, DWORD bytes)
{
    if (memoryFault == MemoryFault::Always ||
        (memoryFault == MemoryFault::AtExit && WaitForSingleObject(process, 0) == WAIT_OBJECT_0))
    {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return __real_K32GetProcessMemoryInfo(process, memory, bytes);
}

namespace
{
using namespace std::chrono_literals;
constexpr std::uint64_t MiB = 1024 * 1024;

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void checkFinished(const RunResult& result)
{
    require(result.completed && result.state == ProcessState::Finished && result.errorCode == 0 &&
            result.exitCode == 0 && result.elapsedMs > 0.0 &&
            !result.stdoutMayBeIncomplete && !result.stderrMayBeIncomplete,
            "Expected a successful measured run");
}

void checkExitCounters(const ResourceSummary& summary)
{
    require(summary.cpuSource == CounterSource::AtExit && summary.cpuTimes &&
            summary.ioSource == CounterSource::AtExit && summary.io,
            "Expected the CPU and I/O counters from a signaled process");
}

DWORD handleCount()
{
    DWORD count = 0;
    require(GetProcessHandleCount(GetCurrentProcess(), &count) != FALSE, "Could not count HANDLEs");
    return count;
}

struct ObservedRun
{
    RunResult result;
    ResourceSnapshot initial;
    ResourceSnapshot terminal;
    std::vector<ResourceSnapshot> updates;
    std::string stdoutText;
};

ObservedRun observe(ProcessRunner& runner, const ProcessConfig& config)
{
    ObservedRun run;
    ProcessCallbacks callbacks;
    callbacks.onStdout = [&](std::string_view bytes) { run.stdoutText.append(bytes); };
    callbacks.onStateChanged = [&](const ProcessSnapshot& snapshot) {
        if (snapshot.state == ProcessState::Running)
            run.initial = snapshot.resources;
        else if (snapshot.state == ProcessState::Finished)
            run.terminal = snapshot.resources;
    };
    callbacks.onUpdate = [&](const ProcessSnapshot& snapshot) {
        run.updates.push_back(snapshot.resources);
    };
    run.result = runner.run(config, callbacks);
    checkFinished(run.result);
    return run;
}

void checkFormulas()
{
    using namespace process_monitor_detail;
    constexpr auto max = (std::numeric_limits<std::uint64_t>::max)();
    const CpuCounters before{max - 1'000'000, max - 1'000'000};
    const CpuCounters after{max, max};
    const auto busy = intervalCpuUsage(before, after, 100.0, 8);
    require(busy && busy->corePercent == 200.0 && busy->totalPercent == 25.0,
            "Wrong CPU delta or multicore normalization");
    const auto large = intervalCpuUsage({}, after, 100.0, 0);
    require(large && std::isfinite(large->corePercent) && large->corePercent > 3.0e15 &&
            !large->totalPercent, "Large CPU sum overflowed or division by zero was allowed");
    require(!intervalCpuUsage(before, after, 0.0, 8) &&
            !intervalCpuUsage(before, after, -1.0, 8) &&
            !intervalCpuUsage(after, before, 100.0, 8),
            "An invalid CPU interval yielded a value");

    const IoCounters oldIo{max - 10, max - 20, max, max - 2, max - 4, max};
    const IoCounters newIo{max, max, max, max, max, max};
    const auto rates = intervalIoRates(oldIo, newIo, 0.5);
    require(rates && rates->readBytesPerSecond == 20.0 && rates->writeBytesPerSecond == 40.0 &&
            rates->readOperationsPerSecond == 4.0 && rates->writeOperationsPerSecond == 8.0,
            "I/O delta lost precision near UINT64_MAX");
    require(!intervalIoRates(oldIo, newIo, 0.0) && !intervalIoRates(oldIo, newIo, -1.0) &&
            !intervalIoRates(newIo, oldIo, 0.5) &&
            !intervalIoRates({}, newIo, std::numeric_limits<double>::denorm_min()),
            "Invalid or overflowing I/O rate yielded a value");

    const auto zero = intervalIoRates(newIo, newIo, 1.0);
    require(zero && zero->readBytesPerSecond == 0.0 && zero->writeOperationsPerSecond == 0.0,
            "A measured zero rate should be available");
}
}

int wmain(int argc, wchar_t* argv[])
{
    if (argc != 2)
    {
        std::cerr << "Usage: process_monitor_tests.exe <test child path>\n";
        return 2;
    }

    const auto child = std::filesystem::absolute(argv[1]);
    const auto configFor = [&](std::vector<std::wstring> args) {
        return ProcessConfig{child, child.parent_path(), std::move(args)};
    };
    ProcessRunner runner;
    const char* test = "";
    try
    {
        test = "T30";
        const auto single = observe(runner, configFor({L"--cpu-single"}));
        const auto& cpu = single.result.resources;
        checkExitCounters(cpu);
        require(cpu.cpuTimes->userMs > 0.0 && cpu.cpuTimes->kernelMs >= 0.0 &&
                cpu.cpuTimes->totalMs == cpu.cpuTimes->userMs + cpu.cpuTimes->kernelMs,
                "CPU time was missing or inconsistent");

        test = "T31";
        const auto idle = observe(runner, configFor({L"--periodic"}));
        require(idle.result.resources.averageCpuUsage &&
                idle.result.resources.averageCpuUsage->corePercent < 25.0,
                "An idle child showed high average CPU usage");

        test = "T32";
        require(cpu.averageCpuUsage && cpu.averageCpuUsage->corePercent > 30.0 &&
                cpu.maxSampledCpuUsage && cpu.maxSampledCpuUsage->corePercent > 40.0 &&
                std::ranges::any_of(single.updates, [](const ResourceSnapshot& sample) {
                    return sample.cpuUsage && sample.cpuUsage->corePercent > 30.0;
                }), "Running computation did not show live CPU usage");

        test = "T33";
        const auto multi = observe(runner, configFor({L"--cpu-multi", L"4"}));
        const auto& multiCpu = multi.result.resources;
        checkExitCounters(multiCpu);
        require(multi.stdoutText.starts_with("CPU threads: 4, checksum: ") &&
                multiCpu.averageCpuUsage && multiCpu.averageCpuUsage->corePercent > 30.0 &&
                multiCpu.maxSampledCpuUsage, "Multithreaded computation was not measured");

        test = "T34";
        require(multiCpu.logicalProcessorCount && *multiCpu.logicalProcessorCount > 0 &&
                multiCpu.averageCpuUsage->totalPercent && multiCpu.maxSampledCpuUsage->totalPercent,
                "CPU normalization data was missing");
        const auto checkCpuScales = [&](const CpuUsage& usage) {
            require(usage.totalPercent &&
                    std::abs(*usage.totalPercent - usage.corePercent / *multiCpu.logicalProcessorCount) < 1e-8,
                    "Invalid CPU total scale");
        };
        checkCpuScales(*multiCpu.averageCpuUsage);
        checkCpuScales(*multiCpu.maxSampledCpuUsage);
        for (const auto& sample : multi.updates)
        {
            if (sample.cpuUsage)
                checkCpuScales(*sample.cpuUsage);
        }
        require(std::abs(multiCpu.averageCpuUsage->corePercent -
                         100.0 * multiCpu.cpuTimes->totalMs / multi.result.elapsedMs) < 1e-8,
                "Average CPU did not use the measured execution interval");

        test = "T35";
        require(single.initial.cpuTimes && single.initial.io &&
                !single.initial.cpuUsage && !single.initial.ioRates,
                "The first snapshot invented a rate");

        test = "T36";
        const auto memoryRun = observe(runner, configFor({L"--memory", L"64"}));
        std::optional<MemoryCounters> baseline = memoryRun.initial.memory;
        std::optional<MemoryCounters> lastLiveMemory = baseline;
        std::uint64_t maxWorking = 0;
        std::uint64_t osPeak = 0;
        for (const auto& sample : memoryRun.updates)
        {
            if (sample.memory)
            {
                if (!baseline)
                    baseline = sample.memory;
                lastLiveMemory = sample.memory;
                maxWorking = std::max(maxWorking, sample.memory->workingSetBytes);
                osPeak = std::max(osPeak, sample.memory->peakWorkingSetBytes);
            }
        }
        require(baseline && maxWorking >= baseline->workingSetBytes + 48 * MiB,
                "Touching committed pages did not raise the working set");

        test = "T37";
        const auto& memory = memoryRun.result.resources.memory;
        require(memory.peakWorkingSetBytes && osPeak >= maxWorking &&
                *memory.peakWorkingSetBytes >= osPeak && lastLiveMemory &&
                memory.lastWorkingSetBytes == lastLiveMemory->workingSetBytes,
                "Missing or inconsistent Windows peak working set");

        test = "T38";
        require(memory.maxObservedPrivateUsageBytes && baseline &&
                *memory.maxObservedPrivateUsageBytes >= baseline->privateUsageBytes + 48 * MiB &&
                memory.lastPrivateUsageBytes == lastLiveMemory->privateUsageBytes &&
                memory.pageFaultCount && *memory.pageFaultCount >= baseline->pageFaultCount,
                "Private commit or page faults were missing");

        test = "T39";
        const auto ioRun = observe(runner, configFor({L"--io", L"24"}));
        const auto& io = ioRun.result.resources;
        checkExitCounters(io);
        require(io.io->readBytes >= 24 * MiB && io.io->writeBytes >= 24 * MiB &&
                io.io->readOperations >= 24 && io.io->writeOperations >= 24,
                "Windows I/O accounting missed the test transfers");

        test = "T40";
        const bool observedRead = std::ranges::any_of(ioRun.updates, [](const ResourceSnapshot& sample) {
            return sample.ioRates && sample.ioRates->readBytesPerSecond > 0.0 &&
                   sample.ioRates->readOperationsPerSecond > 0.0;
        });
        const bool observedWrite = std::ranges::any_of(ioRun.updates, [](const ResourceSnapshot& sample) {
            return sample.ioRates && sample.ioRates->writeBytesPerSecond > 0.0 &&
                   sample.ioRates->writeOperationsPerSecond > 0.0;
        });
        require(observedRead && observedWrite && io.averageIoRates &&
                std::abs(io.averageIoRates->readBytesPerSecond /
                         (static_cast<double>(io.io->readBytes) * 1000.0 / ioRun.result.elapsedMs) - 1.0) < 1e-8 &&
                io.averageIoRates->writeBytesPerSecond > 0.0, "I/O rates were unavailable or invalid");

        test = "T41";
        const auto quickConfig = configFor({L"--quick"});
        const auto quick = observe(runner, quickConfig);
        checkExitCounters(quick.result.resources);
        require(quick.terminal.cpuTimes && quick.terminal.io &&
                !quick.terminal.cpuUsage && !quick.terminal.ioRates,
                "Missing terminal counters or an invented final interval");

        test = "T42";
        std::stop_source stop;
        ProcessCallbacks stopOnUpdate;
        stopOnUpdate.onUpdate = [&](const ProcessSnapshot&) { stop.request_stop(); };
        const auto stopped = runner.run(configFor({L"--long"}), stopOnUpdate, stop.get_token());
        require(stopped.completed && stopped.state == ProcessState::Stopped &&
                stopped.exitCode == ERROR_CANCELLED && stopped.errorCode == 0,
                "Expected confirmed Stop");
        checkExitCounters(stopped.resources);
        require(stopped.resources.averageCpuUsage && stopped.resources.averageIoRates,
                "Stopped process lost lifetime averages");

        test = "T43";
        const auto repeat = observe(runner, quickConfig);
        const auto& reset = repeat.result.resources;
        checkExitCounters(reset);
        require(reset.cpuTimes->totalMs < cpu.cpuTimes->totalMs && reset.io->writeBytes < io.io->writeBytes &&
                (!repeat.updates.empty() || !reset.maxSampledCpuUsage) &&
                (!reset.memory.maxObservedPrivateUsageBytes ||
                 *reset.memory.maxObservedPrivateUsageBytes < *memory.maxObservedPrivateUsageBytes),
                "Counters or peaks from an earlier process carried over");

        test = "T44";
        memoryFault = MemoryFault::Always;
        const auto missing = observe(runner, configFor({L"--periodic"}));
        checkExitCounters(missing.result.resources);
        require(missing.result.resources.memory.peakAndFaultsSource == CounterSource::Unavailable &&
                !missing.result.resources.memory.lastWorkingSetBytes &&
                !missing.result.resources.memory.maxObservedPrivateUsageBytes &&
                missing.result.resources.errors.memory &&
                missing.result.resources.errors.memory->code == ERROR_ACCESS_DENIED &&
                std::string_view(missing.result.resources.errors.memory->operation) == "GetProcessMemoryInfo" &&
                std::ranges::any_of(missing.updates, [](const ResourceSnapshot& sample) {
                    return !sample.memory && sample.errors.memory && sample.cpuUsage && sample.ioRates;
                }), "A memory error affected other counters or was lost");

        memoryFault = MemoryFault::AtExit;
        const auto stale = observe(runner, configFor({L"--periodic"}));
        memoryFault = MemoryFault::None;
        checkExitCounters(stale.result.resources);
        require(stale.result.resources.memory.peakAndFaultsSource == CounterSource::LastSample &&
                stale.result.resources.memory.lastWorkingSetBytes && !stale.terminal.memory &&
                stale.result.resources.errors.memory &&
                stale.result.resources.errors.memory->code == ERROR_ACCESS_DENIED,
                "A failed final memory query did not retain the last successful sample");

        test = "T45";
        checkFormulas();

        test = "T46";
        std::this_thread::sleep_for(40ms);
        const DWORD before = handleCount();
        for (int i = 0; i < 32; ++i)
        {
            const auto result = runner.run(quickConfig);
            checkFinished(result);
            checkExitCounters(result.resources);
        }
        std::this_thread::sleep_for(40ms);
        const DWORD after = handleCount();
        if (before != after)
            throw std::runtime_error("HANDLE count changed from " + std::to_string(before) +
                                     " to " + std::to_string(after));

        test = "T47";
        std::size_t stdoutBytes = 0;
        std::size_t stderrBytes = 0;
        const auto heavy = runner.run(configFor({L"--large"}), {
            [&](std::string_view bytes) { stdoutBytes += bytes.size(); },
            [&](std::string_view bytes) { stderrBytes += bytes.size(); }
        });
        checkFinished(heavy);
        checkExitCounters(heavy.resources);
        require(stdoutBytes == 4 * MiB && stderrBytes == 4 * MiB &&
                heavy.resources.io->writeBytes >= stdoutBytes + stderrBytes,
                "Pipe output was lost or absent from Windows I/O accounting");

        test = "T48";
        const auto mixed = runner.run(configFor({L"--mixed"}));
        checkFinished(mixed);
        checkExitCounters(mixed.resources);
        require(mixed.resources.cpuTimes->userMs > 0.0 && mixed.resources.memory.maxObservedPrivateUsageBytes &&
                *mixed.resources.memory.maxObservedPrivateUsageBytes >= 32 * MiB &&
                mixed.resources.io->readBytes >= 24 * MiB && mixed.resources.io->writeBytes >= 24 * MiB,
                "Mixed workload was not measured without callbacks");

        std::cout << "T30-T48 passed.\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << test << " failed. " << error.what() << '\n';
        return 1;
    }
    return 0;
}
