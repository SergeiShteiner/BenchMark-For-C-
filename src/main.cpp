#include "runtime/ProcessRunner.hpp"

#include <conio.h>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <mutex>
#include <stdexcept>
#include <windows.h>

namespace
{
bool isConsole(DWORD standardHandle)
{
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(standardHandle), &mode) != FALSE;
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
