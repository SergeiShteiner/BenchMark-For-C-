#include "../src/runtime/ProcessRunner.hpp"
#include "../src/utils/UniqueHandle.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Capture
{
    RunResult result;
    std::string out;
    std::string err;
    Clock::duration stdoutDelay{};
    Clock::duration stderrDelay{};
};

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

Capture capture(ProcessRunner& runner, const ProcessConfig& config)
{
    Capture captured;
    const auto start = Clock::now();
    const auto append = [&](std::string& stream, Clock::duration& delay, std::string_view bytes) {
        if (stream.empty())
            delay = Clock::now() - start;
        stream.append(bytes);
    };
    captured.result = runner.run(config, {
        [&](std::string_view bytes) { append(captured.out, captured.stdoutDelay, bytes); },
        [&](std::string_view bytes) { append(captured.err, captured.stderrDelay, bytes); }
    });
    return captured;
}

void checkSuccess(const RunResult& result, DWORD exitCode = 0)
{
    require(result.completed && result.errorCode == 0 && result.exitCode == exitCode &&
            result.pid != 0 && result.threadId != 0 && result.elapsedMs >= 0.0 &&
            !result.stdoutMayBeIncomplete && !result.stderrMayBeIncomplete,
            "Unexpected process result");
}

void checkText(const Capture& captured, std::string_view out, std::string_view err,
               DWORD exitCode = 0)
{
    checkSuccess(captured.result, exitCode);
    require(captured.out == out, "Unexpected stdout bytes");
    require(captured.err == err, "Unexpected stderr bytes");
}

void checkLarge(std::string_view stream, unsigned char seed)
{
    require(stream.size() == 4 * 1024 * 1024, "Incorrect length of large output");
    for (std::size_t i = 0; i < stream.size(); ++i)
        require(static_cast<unsigned char>(stream[i]) == (i + seed) % 256,
                "Incorrect byte in large output");
}

DWORD handleCount()
{
    DWORD count = 0;
    require(GetProcessHandleCount(GetCurrentProcess(), &count) != FALSE,
            "Could not count process handles");
    return count;
}
}

int wmain(int argc, wchar_t* argv[])
{
    if (argc != 2)
    {
        std::cerr << "Usage: process_runner_tests.exe <test child path with spaces>\n";
        return 2;
    }

    const auto executable = std::filesystem::absolute(argv[1]);
    ProcessRunner runner;
    const auto configFor = [&](std::vector<std::wstring> arguments) {
        return ProcessConfig{executable, executable.parent_path(), std::move(arguments)};
    };
    const auto run = [&](const wchar_t* mode) {
        return capture(runner, configFor({mode}));
    };

    const char* test = "";
    try
    {
        test = "T01";
        checkText(run(L"--stdout"), "  stdout line  \r\n", "");

        test = "T02";
        checkText(run(L"--stderr"), "", "  stderr line  \r\n");

        test = "T03";
        checkText(run(L"--both"), "both stdout\r\n", "both stderr\r\n");

        test = "T04";
        const auto periodic = run(L"--periodic");
        checkText(periodic, "first\r\nthird\r\n", "second\r\n");
        const auto elapsed = std::chrono::duration<double, std::milli>(periodic.result.elapsedMs);
        require(periodic.stdoutDelay + 400ms < elapsed && periodic.stderrDelay + 200ms < elapsed,
                "Output did not arrive during the child's run");

        test = "T05";
        checkText(run(L"--silent"), "", "");

        test = "T06";
        const auto large = run(L"--large");
        checkSuccess(large.result);
        checkLarge(large.out, 0);
        checkLarge(large.err, 97);

        test = "T07";
        checkText(run(L"--partial"), "trailing spaces  ", "");

        test = "T08";
        checkText(run(L"--quick"), "", "");

        test = "T09";
        checkText(run(L"--exit-code"), "", "", 37);

        test = "T10";
        auto missing = configFor({});
        missing.executable += L".missing";
        const auto failed = runner.run(missing);
        require(!failed.completed && failed.errorCode == ERROR_FILE_NOT_FOUND &&
                failed.errorOperation == L"CreateProcessW", "Unexpected missing executable error");

        test = "T11";
        // Measure the settled process-wide handle count on both sides.
        // Runtime cleanup can overlap an immediate snapshot as threads exit.
        std::this_thread::sleep_for(40ms);
        const DWORD before = handleCount();
        for (int i = 0; i < 32; ++i)
        {
            checkText(run(L"--last"), "last stdout bytes", "last stderr bytes");
            require(runner.run(missing).errorCode == ERROR_FILE_NOT_FOUND, "Unexpected launch result");
        }
        std::this_thread::sleep_for(40ms);
        const DWORD after = handleCount();
        if (after != before)
            throw std::runtime_error("Handle count changed from " + std::to_string(before) +
                                     " to " + std::to_string(after));

        test = "T12";
        require(executable.filename().wstring().find(L' ') != std::wstring::npos,
                "Use a test executable filename containing a space");
        checkText(capture(runner, configFor({L"--args", L"two words", L"", L"quote\" and slash\\",
                                            L"\u041f\u0440\u0438\u0432\u0435\u0442"})),
                  "arguments OK\r\n", "");

        test = "T13";
        checkText(run(L"--last"), "last stdout bytes", "last stderr bytes");

        test = "T14";
        const auto stderrOnly = run(L"--large-stderr");
        checkSuccess(stderrOnly.result);
        require(stderrOnly.out.empty(), "Unexpected stdout");
        checkLarge(stderrOnly.err, 97);
        std::cout << "T01-T14 passed.\n";

        test = "NUL input and empty callbacks";
        checkSuccess(runner.run(configFor({L"--stdin"})));
        checkSuccess(runner.run(configFor({L"--large"})));

        test = "Handle allowlist";
        SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
        UniqueHandle event(CreateEventW(&security, TRUE, FALSE, nullptr));
        require(event.valid(), "Could not create an inheritable event");
        const auto value = reinterpret_cast<std::uintptr_t>(event.get());
        checkSuccess(runner.run(configFor({L"--probe-handle", std::to_wstring(value)})));
        require(WaitForSingleObject(event.get(), 0) == WAIT_TIMEOUT, "Unrelated handle inherited");

        test = "Throwing callback";
        int calls = 0;
        const auto brokenConsumer = runner.run(configFor({L"--large-stderr"}), {
            {},
            [&](std::string_view) {
                ++calls;
                throw std::runtime_error("Consumer failed");
            }
        });
        require(calls == 1 && brokenConsumer.completed && brokenConsumer.exitCode == 0 &&
                brokenConsumer.errorCode == ERROR_UNHANDLED_EXCEPTION &&
                brokenConsumer.errorOperation == L"output callback (stderr)",
                "Callback exception was not handled and reported");

        test = "Timing excludes reader shutdown";
        const auto start = Clock::now();
        const auto delayed = runner.run(configFor({L"--last"}), {
            [](std::string_view) { std::this_thread::sleep_for(600ms); }, {}
        });
        checkSuccess(delayed);
        const auto wall = Clock::now() - start;
        require(wall - std::chrono::duration<double, std::milli>(delayed.elapsedMs) > 250ms,
                "Execution time includes output handling");

        test = "Inherited pipe handles in descendant";
        const auto descendantStart = Clock::now();
        const auto descendant = run(L"--descendant");
        require(descendant.result.completed && descendant.result.errorCode == 0 &&
                descendant.result.exitCode == 0 && descendant.result.stdoutMayBeIncomplete &&
                descendant.result.stderrMayBeIncomplete, "Expected controlled capture cutoff");
        require(descendant.out == "parent tail" && descendant.err == "parent error tail",
                "Lost the child's final bytes");
        require(Clock::now() - descendantStart < 3s, "BuildScope waited for the descendant");
        std::cout << "Additional IPC checks passed.\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << test << " failed. " << error.what() << '\n';
        return 1;
    }
    return 0;
}
