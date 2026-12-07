#pragma once

#include <cstdint>
#include <optional>

struct CpuTimes
{
    double userMs;
    double kernelMs;
    double totalMs;
};

struct CpuUsage
{
    double corePercent;
    std::optional<double> totalPercent;
};

struct MemoryCounters
{
    std::uint64_t workingSetBytes;
    std::uint64_t peakWorkingSetBytes;
    std::uint64_t privateUsageBytes;
    std::uint64_t pageFaultCount;
};

struct IoCounters
{
    std::uint64_t readBytes;
    std::uint64_t writeBytes;
    std::uint64_t otherBytes;
    std::uint64_t readOperations;
    std::uint64_t writeOperations;
    std::uint64_t otherOperations;
};

struct IoRates
{
    double readBytesPerSecond;
    double writeBytesPerSecond;
    double readOperationsPerSecond;
    double writeOperationsPerSecond;
};

struct MonitorError
{
    std::uint32_t code;
    const char* operation;
};

struct MonitorErrors
{
    std::optional<MonitorError> cpu{};
    std::optional<MonitorError> memory{};
    std::optional<MonitorError> io{};
    std::optional<MonitorError> processorCount{};
};

struct ResourceSnapshot
{
    std::optional<CpuTimes> cpuTimes{};
    std::optional<CpuUsage> cpuUsage{};
    std::optional<MemoryCounters> memory{};
    std::optional<IoCounters> io{};
    std::optional<IoRates> ioRates{};
    std::optional<std::uint32_t> logicalProcessorCount{};
    MonitorErrors errors{};
};

enum class CounterSource
{
    Unavailable,
    LastSample,
    AtExit
};

struct MemorySummary
{
    std::optional<std::uint64_t> lastWorkingSetBytes{};
    std::optional<std::uint64_t> lastPrivateUsageBytes{};
    std::optional<std::uint64_t> maxObservedPrivateUsageBytes{};

    std::optional<std::uint64_t> peakWorkingSetBytes{};
    std::optional<std::uint64_t> pageFaultCount{};
    CounterSource peakAndFaultsSource = CounterSource::Unavailable;
};

struct ResourceSummary
{
    std::optional<CpuTimes> cpuTimes{};
    CounterSource cpuSource = CounterSource::Unavailable;
    std::optional<CpuUsage> averageCpuUsage{};
    std::optional<CpuUsage> maxSampledCpuUsage{};
    std::optional<std::uint32_t> logicalProcessorCount{};

    MemorySummary memory{};

    std::optional<IoCounters> io{};
    CounterSource ioSource = CounterSource::Unavailable;
    std::optional<IoRates> averageIoRates{};

    MonitorErrors errors{};
};
