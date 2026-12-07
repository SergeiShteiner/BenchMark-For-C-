#include "ProcessMonitor.hpp"

#include <algorithm>
#include <cmath>
#include <psapi.h>

namespace
{
std::uint64_t fileTimeTicks(FILETIME time) noexcept
{
    // FILETIME stores the high and low halves of a 64-bit count of 100 ns units.
    return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

CpuTimes toMilliseconds(process_monitor_detail::CpuCounters counters) noexcept
{
    // Convert before adding, so even two full-width tick counts cannot overflow.
    const double user = static_cast<double>(counters.userTicks) / 10000.0;
    const double kernel = static_cast<double>(counters.kernelTicks) / 10000.0;
    return {user, kernel, user + kernel};
}

std::optional<CpuUsage> cpuUsage(double cpuMs, double wallMs, std::uint32_t processors) noexcept
{
    if (wallMs <= 0.0 || !std::isfinite(wallMs))
        return std::nullopt;

    // GetProcessTimes sums CPU time across threads. 100% is one logical core,
    // so more than 100% is meaningful. Short readings can also be noisy.
    const double core = (cpuMs / wallMs) * 100.0;
    if (!std::isfinite(core))
        return std::nullopt;

    CpuUsage usage{core, std::nullopt};
    if (processors != 0)
        usage.totalPercent = core / processors;
    return usage;
}
}

std::optional<CpuUsage> process_monitor_detail::intervalCpuUsage(
    CpuCounters previous, CpuCounters current, double wallMs, std::uint32_t processors) noexcept
{
    if (current.userTicks < previous.userTicks || current.kernelTicks < previous.kernelTicks)
        return std::nullopt;

    const auto cpu = toMilliseconds({current.userTicks - previous.userTicks,
                                     current.kernelTicks - previous.kernelTicks});
    return cpuUsage(cpu.totalMs, wallMs, processors);
}

std::optional<IoRates> process_monitor_detail::intervalIoRates(
    const IoCounters& previous, const IoCounters& current, double wallSeconds) noexcept
{
    if (wallSeconds <= 0.0 || !std::isfinite(wallSeconds) ||
        current.readBytes < previous.readBytes || current.writeBytes < previous.writeBytes ||
        current.readOperations < previous.readOperations ||
        current.writeOperations < previous.writeOperations)
        return std::nullopt;

    // Windows reports cumulative I/O, including pipes and devices. Rates use
    // integer deltas first, then divide by the actual elapsed seconds.
    const IoRates rates{
        static_cast<double>(current.readBytes - previous.readBytes) / wallSeconds,
        static_cast<double>(current.writeBytes - previous.writeBytes) / wallSeconds,
        static_cast<double>(current.readOperations - previous.readOperations) / wallSeconds,
        static_cast<double>(current.writeOperations - previous.writeOperations) / wallSeconds
    };
    if (!std::isfinite(rates.readBytesPerSecond) || !std::isfinite(rates.writeBytesPerSecond) ||
        !std::isfinite(rates.readOperationsPerSecond) || !std::isfinite(rates.writeOperationsPerSecond))
        return std::nullopt;
    return rates;
}

ProcessMonitor::ProcessMonitor(HANDLE process) noexcept : process_(process)
{
    if (const DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS))
        summary_.logicalProcessorCount = count;
    else
        summary_.errors.processorCount = MonitorError{GetLastError(), "GetActiveProcessorCount"};
}

ResourceSnapshot ProcessMonitor::sample() noexcept
{
    collect(CounterSource::LastSample);
    return snapshot_;
}

ResourceSummary ProcessMonitor::finish(double elapsedMs) noexcept
{
    // Read lifetime counters with the process handle still open. No interval
    // rate is calculated here, since the process has already stopped running.
    collect(CounterSource::AtExit);
    if (snapshot_.cpuTimes)
        summary_.averageCpuUsage = cpuUsage(snapshot_.cpuTimes->totalMs, elapsedMs,
                                            summary_.logicalProcessorCount.value_or(0));
    if (snapshot_.io)
        summary_.averageIoRates = process_monitor_detail::intervalIoRates(
            {}, *snapshot_.io, elapsedMs / 1000.0);
    return summary_;
}

void ProcessMonitor::collect(CounterSource source) noexcept
{
    snapshot_ = {};
    snapshot_.logicalProcessorCount = summary_.logicalProcessorCount;
    snapshot_.errors.processorCount = summary_.errors.processorCount;
    const bool live = source == CounterSource::LastSample;

    FILETIME creation{}, exit{}, kernel{}, user{};
    if (GetProcessTimes(process_, &creation, &exit, &kernel, &user))
    {
        // The user and kernel fields are cumulative CPU durations. The
        // creation/exit fields are wall timestamps and aren't used for rates.
        const TimedCpu current{{fileTimeTicks(user), fileTimeTicks(kernel)}, Clock::now()};
        summary_.cpuTimes = snapshot_.cpuTimes = toMilliseconds(current.counters);
        summary_.cpuSource = source;
        if (live)
        {
            if (previousCpu_)
            {
                const double ms = std::chrono::duration<double, std::milli>(
                    current.time - previousCpu_->time).count();
                snapshot_.cpuUsage = process_monitor_detail::intervalCpuUsage(
                    previousCpu_->counters, current.counters, ms,
                    summary_.logicalProcessorCount.value_or(0));
                if (snapshot_.cpuUsage && (!summary_.maxSampledCpuUsage ||
                    snapshot_.cpuUsage->corePercent > summary_.maxSampledCpuUsage->corePercent))
                    summary_.maxSampledCpuUsage = snapshot_.cpuUsage;
            }
            previousCpu_ = current;
        }
    }
    else
    {
        snapshot_.errors.cpu = summary_.errors.cpu = MonitorError{GetLastError(), "GetProcessTimes"};
    }

    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if (GetProcessMemoryInfo(process_, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), memory.cb))
    {
        // Working Set counts resident pages, including shared pages. Private
        // commit measures committed private memory, including nonresident pages.
        snapshot_.memory = MemoryCounters{memory.WorkingSetSize, memory.PeakWorkingSetSize,
                                          memory.PrivateUsage, memory.PageFaultCount};
        auto& accumulated = summary_.memory;
        // The lifetime peak is the OS counter. At exit, live Working Set and
        // private commit can already have been reclaimed, so preserve the
        // last live readings for those fields.
        accumulated.peakWorkingSetBytes = memory.PeakWorkingSetSize;
        accumulated.pageFaultCount = memory.PageFaultCount;
        accumulated.peakAndFaultsSource = source;
        if (live)
        {
            accumulated.lastWorkingSetBytes = memory.WorkingSetSize;
            accumulated.lastPrivateUsageBytes = memory.PrivateUsage;
            accumulated.maxObservedPrivateUsageBytes = std::max(
                snapshot_.memory->privateUsageBytes, accumulated.maxObservedPrivateUsageBytes.value_or(0));
        }
    }
    else
    {
        snapshot_.errors.memory = summary_.errors.memory = MonitorError{GetLastError(), "GetProcessMemoryInfo"};
    }

    IO_COUNTERS io{};
    if (GetProcessIoCounters(process_, &io))
    {
        const TimedIo current{{io.ReadTransferCount, io.WriteTransferCount, io.OtherTransferCount,
                               io.ReadOperationCount, io.WriteOperationCount, io.OtherOperationCount},
                              Clock::now()};
        summary_.io = snapshot_.io = current.counters;
        summary_.ioSource = source;
        if (live)
        {
            if (previousIo_)
            {
                const double seconds = std::chrono::duration<double>(current.time - previousIo_->time).count();
                snapshot_.ioRates = process_monitor_detail::intervalIoRates(
                    previousIo_->counters, current.counters, seconds);
            }
            previousIo_ = current;
        }
    }
    else
    {
        snapshot_.errors.io = summary_.errors.io = MonitorError{GetLastError(), "GetProcessIoCounters"};
    }
}
