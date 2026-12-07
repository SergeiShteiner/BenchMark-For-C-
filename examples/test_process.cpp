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
#include <string_view>
#include "../src/utils/UniqueHandle.hpp"

namespace
{
using namespace std::chrono_literals;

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
        return runScenario(argc, argv);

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
