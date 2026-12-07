#pragma once

#include "ResourceMetrics.hpp"

#include <chrono>
#include <windows.h>

namespace process_monitor_detail
{
struct CpuCounters
{
    std::uint64_t userTicks;
    std::uint64_t kernelTicks;
};

// Separate calculations so counter resets and extreme values can be tested
// without relying on process load or Windows timer resolution.
std::optional<CpuUsage> intervalCpuUsage(CpuCounters previous, CpuCounters current,
                                        double wallMs, std::uint32_t logicalProcessorCount) noexcept;
std::optional<IoRates> intervalIoRates(const IoCounters& previous, const IoCounters& current,
                                       double wallSeconds) noexcept;
}

class ProcessMonitor
{
public:
    // Borrowed handle owned by ProcessRunner. All calls are on its control thread.
    explicit ProcessMonitor(HANDLE process) noexcept;

    ResourceSnapshot sample() noexcept;
    ResourceSummary finish(double elapsedMs) noexcept;
    const ResourceSnapshot& latestSnapshot() const noexcept { return snapshot_; }

private:
    void collect(CounterSource source) noexcept;

    using Clock = std::chrono::steady_clock;
    struct TimedCpu
    {
        process_monitor_detail::CpuCounters counters;
        Clock::time_point time;
    };
    struct TimedIo
    {
        IoCounters counters;
        Clock::time_point time;
    };

    HANDLE process_;
    std::optional<TimedCpu> previousCpu_;
    std::optional<TimedIo> previousIo_;
    ResourceSnapshot snapshot_;
    ResourceSummary summary_;
};
