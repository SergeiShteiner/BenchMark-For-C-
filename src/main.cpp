#include "runtime/ProcessRunner.hpp"

#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <mutex>
#include <stdexcept>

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

    const ProcessCallbacks callbacks{
        [&](std::string_view bytes) { write(stdout, bytes, stdoutNeedsNewline); },
        [&](std::string_view bytes) { write(stderr, bytes, stderrNeedsNewline); }
    };
    ProcessRunner runner;
    const RunResult result = runner.run(config, callbacks);

    if (result.completed)
    {
        // The readers are joined. Keep the report readable after a partial line.
        if (stdoutNeedsNewline)
            std::fputs("\r\n", stdout);
        std::printf("Child PID: %u\r\n", static_cast<unsigned>(result.pid));
        std::printf("Child thread ID: %u\r\n", static_cast<unsigned>(result.threadId));
        std::printf("Execution time: %.6g ms\r\n", result.elapsedMs);
        std::printf("Exit code: %u\r\n", static_cast<unsigned>(result.exitCode));
    }

    if (stderrNeedsNewline &&
        (result.stdoutMayBeIncomplete || result.stderrMayBeIncomplete || result.errorCode != 0))
        std::fputs("\r\n", stderr);
    if (result.stdoutMayBeIncomplete)
        std::fputs("Warning: stdout remained open after the child exited.\r\n", stderr);
    if (result.stderrMayBeIncomplete)
        std::fputs("Warning: stderr remained open after the child exited.\r\n", stderr);
    if (result.errorCode != 0)
        std::fprintf(stderr, "%ls failed. Error: %u\r\n", result.errorOperation.c_str(),
                     static_cast<unsigned>(result.errorCode));

    return result.completed && result.errorCode == 0 ? 0 : 1;
}
