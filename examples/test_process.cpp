#include <iostream>
#include <array>
#include <thread>
#include <chrono>
#include <string>
#include <windows.h>
#include <filesystem>
#include <cstdio>
#include <cstdint>
#include <fcntl.h>
#include <io.h>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <vector>
#include <string_view>
#include "../src/utils/UniqueHandle.hpp"

namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr std::size_t bytesPerMiB = 1024 * 1024;

std::size_t amountArgument(int argc, wchar_t* argv[], std::size_t fallback)
{
    if (argc < 3)
        return fallback;

    const std::wstring_view argument = argv[2];
    std::size_t consumed = 0;
    const auto value = std::stoull(argv[2], &consumed);
    if (consumed != argument.size() || argument.find_first_not_of(L"0123456789") != std::wstring_view::npos ||
        value == 0 || value > (std::numeric_limits<std::size_t>::max)())
        throw std::invalid_argument("Expected a positive integer");
    return static_cast<std::size_t>(value);
}

std::uint64_t calculateUntil(Clock::time_point deadline, std::uint64_t value)
{
    do
    {
        for (int i = 0; i < 8192; ++i)
        {
            value ^= value << 13;
            value ^= value >> 7;
            value ^= value << 17;
        }
    } while (Clock::now() < deadline);
    return value;
}

void exerciseCpu(std::size_t threadCount)
{
    std::vector<std::uint64_t> results(threadCount);
    const auto deadline = Clock::now() + 1500ms;
    if (threadCount == 1)
        results[0] = calculateUntil(deadline, 1);
    else
    {
        std::vector<std::jthread> workers;
        workers.reserve(threadCount);
        for (std::size_t i = 0; i < threadCount; ++i)
            workers.emplace_back([&, i] { results[i] = calculateUntil(deadline, i + 1); });
    } // Join before using the results.

    std::uint64_t checksum = 0;
    for (const auto value : results)
        checksum ^= value;
    // The calculation has a visible result even in an optimized build.
    std::cout << "CPU threads: " << threadCount << ", checksum: " << checksum << std::endl;
}

auto allocateAndTouch(std::size_t mebibytes)
{
    if (mebibytes > (std::numeric_limits<std::size_t>::max)() / bytesPerMiB)
        throw std::overflow_error("Requested memory size is too large");

    const std::size_t size = mebibytes * bytesPerMiB;
    const auto release = [](void* memory) { VirtualFree(memory, 0, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> memory(
        VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), release);
    if (!memory)
        throw std::system_error(GetLastError(), std::system_category(), "VirtualAlloc");

    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    // Force a write to each committed page even with compiler optimizations.
    auto* const pages = static_cast<volatile char*>(memory.get());
    for (std::size_t offset = 0; offset < size; offset += system.dwPageSize)
        pages[offset] = 1;
    return memory;
}

void exerciseIo(std::size_t mebibytes)
{
    wchar_t path[MAX_PATH]{};
    if (!GetTempFileNameW(L".", L"bsc", 0, path))
        throw std::system_error(GetLastError(), std::system_category(), "GetTempFileNameW");

    UniqueHandle file(CreateFileW(path, GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                                  nullptr));
    if (!file.valid())
    {
        const DWORD error = GetLastError();
        DeleteFileW(path);
        throw std::system_error(error, std::system_category(), "CreateFileW");
    }

    std::vector<char> chunk(bytesPerMiB, 'x');
    const auto transfer = [&](bool write) {
        const auto size = static_cast<DWORD>(chunk.size());
        for (std::size_t i = 0; i < mebibytes; ++i)
        {
            DWORD count = 0;
            const BOOL ok = write ? WriteFile(file.get(), chunk.data(), size, &count, nullptr)
                                  : ReadFile(file.get(), chunk.data(), size, &count, nullptr);
            if (!ok)
                throw std::system_error(GetLastError(), std::system_category(), write ? "WriteFile" : "ReadFile");
            if (count != size)
                throw std::runtime_error("Short test file transfer");
            // Spread activity across multiple monitoring intervals.
            std::this_thread::sleep_for(20ms);
        }
    };
    transfer(true);
    if (!SetFilePointerEx(file.get(), LARGE_INTEGER{}, nullptr, FILE_BEGIN))
        throw std::system_error(GetLastError(), std::system_category(), "SetFilePointerEx");
    transfer(false);
    std::cout << "Temporary file: wrote and read " << mebibytes << " MiB" << std::endl;
}

bool writeLarge(std::FILE* stream, unsigned char seed)
{
    constexpr std::size_t blockSize = 16384;
    constexpr std::size_t blocks = 256;
    char block[blockSize];
    for (std::size_t i = 0; i < blockSize; ++i)
        block[i] = static_cast<char>((i + seed) % 256);

    if (_setmode(_fileno(stream), _O_BINARY) == -1)
        return false;
    for (std::size_t i = 0; i < blocks; ++i)
    {
        if (std::fwrite(block, 1, blockSize, stream) != blockSize)
            return false;
    }
    return std::fflush(stream) == 0;
}

void flood(std::FILE* stream, char value)
{
    std::array<char, 16384> block;
    block.fill(value);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    // Keep the pipe busy until Stop. The deadline lets a failing test finish.
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (std::fwrite(block.data(), 1, block.size(), stream) != block.size() ||
            std::fflush(stream) != 0)
            break;
    }
}

int spawnPipeHolder(const wchar_t* executable)
{
    const auto path = std::filesystem::absolute(executable);
    std::wstring command = L"\"" + path.wstring() + L"\" --hold-pipes";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION processInfo{};
    if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, TRUE, 0,
                        nullptr, nullptr, &startup, &processInfo))
    {
        const DWORD error = GetLastError();
        std::cerr << "CreateProcessW failed. Error: " << error << '\n';
        return 2;
    }
    UniqueHandle process(processInfo.hProcess);
    UniqueHandle thread(processInfo.hThread);
    std::cout << "parent tail" << std::flush;
    std::cerr << "parent error tail" << std::flush;
    return 0;
}

int runScenario(int argc, wchar_t* argv[])
{
    const std::wstring_view mode = argv[1];
    if (mode == L"--stdout")
        std::cout << "  stdout line  \n";
    else if (mode == L"--stderr")
        std::cerr << "  stderr line  \n";
    else if (mode == L"--both")
    {
        std::jthread writer([] { std::cout << "both stdout\n" << std::flush; });
        std::cerr << "both stderr\n" << std::flush;
    }
    else if (mode == L"--periodic")
    {
        std::cout << "first\n" << std::flush;
        std::this_thread::sleep_for(600ms);
        std::cerr << "second\n" << std::flush;
        std::this_thread::sleep_for(600ms);
        std::cout << "third\n" << std::flush;
    }
    else if (mode == L"--silent")
        std::this_thread::sleep_for(100ms);
    else if (mode == L"--large")
    {
        bool stdoutOk = false;
        std::jthread writer([&] { stdoutOk = writeLarge(stdout, 0); });
        const bool stderrOk = writeLarge(stderr, 97);
        writer.join();
        return stdoutOk && stderrOk ? 0 : 2;
    }
    else if (mode == L"--partial")
        std::cout << "trailing spaces  " << std::flush;
    else if (mode == L"--quick")
        return 0;
    else if (mode == L"--exit-code")
        return 37;
    else if (mode == L"--exit-cancelled")
        return ERROR_CANCELLED;
    else if (mode == L"--long")
    {
        std::cout << "ready\n" << std::flush;
        std::this_thread::sleep_for(5s);
    }
    else if (mode == L"--flood-stdout")
        flood(stdout, 'O');
    else if (mode == L"--flood-stderr")
        flood(stderr, 'E');
    else if (mode == L"--flood-both")
    {
        std::jthread writer([] { flood(stdout, 'O'); });
        flood(stderr, 'E');
    }
    else if (mode == L"--args")
    {
        if (argc != 6 || argv[2] != std::wstring_view(L"two words") ||
            argv[3] != std::wstring_view(L"") ||
            argv[4] != std::wstring_view(L"quote\" and slash\\") ||
            argv[5] != std::wstring_view(L"\u041f\u0440\u0438\u0432\u0435\u0442"))
            return 2;
        std::cout << "arguments OK\n";
    }
    else if (mode == L"--last")
    {
        std::cout << "last stdout bytes" << std::flush;
        std::cerr << "last stderr bytes" << std::flush;
    }
    else if (mode == L"--large-stderr")
        return writeLarge(stderr, 97) ? 0 : 2;
    else if (mode == L"--stdin")
        return std::getchar() == EOF && std::feof(stdin) ? 0 : 2;
    else if (mode == L"--probe-handle" && argc == 3)
    {
        const auto value = static_cast<std::uintptr_t>(std::stoull(argv[2]));
        SetEvent(reinterpret_cast<HANDLE>(value));
    }
    else if (mode == L"--descendant")
        return spawnPipeHolder(argv[0]);
    else if (mode == L"--hold-pipes")
        std::this_thread::sleep_for(5s);
    else if (mode == L"--cpu-single")
        exerciseCpu(1);
    else if (mode == L"--cpu-multi")
        exerciseCpu(amountArgument(argc, argv, 4));
    else if (mode == L"--memory")
    {
        // Give the monitor time to collect a pre-allocation baseline.
        std::this_thread::sleep_for(350ms);
        const auto memory = allocateAndTouch(amountArgument(argc, argv, 64));
        std::this_thread::sleep_for(2s);
    }
    else if (mode == L"--io")
        exerciseIo(amountArgument(argc, argv, 24));
    else if (mode == L"--mixed")
    {
        exerciseCpu(1);
        const auto memory = allocateAndTouch(32);
        exerciseIo(24);
        std::this_thread::sleep_for(1s);
    }
    else
    {
        std::cerr << "Unknown scenario.\n";
        return 2;
    }
    return 0;
}
}

int wmain(int argc, wchar_t* argv[])
{
    if (argc > 1 && std::wstring_view(argv[1]).starts_with(L"--"))
    {
        try
        {
            return runScenario(argc, argv);
        }
        catch (const std::exception& error)
        {
            std::cerr << error.what() << '\n';
            return 2;
        }
    }

    std::cout << "Working directory: "
          << std::filesystem::current_path()
          << std::endl;

    int steps = 5;

    if (argc > 1)
        steps = std::stoi(argv[1]);

    std::cout << "Child PID: "
              << GetCurrentProcessId() << std::endl;

    std::cout << "Number of steps: "
              << steps << std::endl;

    for (int i = 0; i < steps; ++i)
    {
        std::cout << "Step " << i + 1 << std::endl;
        std::this_thread::sleep_for(
            1s
        );
    }

    return 0;
}
