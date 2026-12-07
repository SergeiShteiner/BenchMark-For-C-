#include "../src/runtime/ProcessRunner.hpp"
#include "../src/utils/UniqueHandle.hpp"

#include <atomic>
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
    require(result.state == ProcessState::Finished && result.completed &&
            result.errorCode == 0 && result.exitCode == exitCode &&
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

void checkStopped(const RunResult& result)
{
    require(result.state == ProcessState::Stopped && result.completed && result.errorCode == 0 &&
            result.exitCode == ERROR_CANCELLED && result.pid != 0 && result.threadId != 0 &&
            result.elapsedMs >= 0.0 && result.elapsedMs < 3000.0 &&
            !result.stdoutMayBeIncomplete && !result.stderrMayBeIncomplete,
            "Expected a confirmed forced stop");
}

void testLifecycle(ProcessRunner& runner, const std::filesystem::path& executable,
                   const wchar_t* cliPath, const char*& test)
{
    using enum ProcessState;
    const auto configFor = [&](const wchar_t* mode) {
        return ProcessConfig{executable, executable.parent_path(), {mode}};
    };
    const auto longRun = configFor(L"--long");
    const auto quick = configFor(L"--quick");
    const auto periodic = configFor(L"--periodic");
    const std::vector naturalStates{Starting, Running, Finished};
    const std::vector stoppedStates{Starting, Running, Stopping, Stopped};
    const auto caller = std::this_thread::get_id();
    std::vector<ProcessState> states;
    const auto observeState = [&](const ProcessSnapshot& snapshot) {
        require(std::this_thread::get_id() == caller, "State callback ran outside the caller thread");
        states.push_back(snapshot.state);
    };

    test = "T15";
    ProcessCallbacks timer;
    std::vector<ProcessSnapshot> updates;
    ProcessSnapshot launched;
    timer.onStateChanged = [&](const ProcessSnapshot& snapshot) {
        observeState(snapshot);
        if (snapshot.state == Running)
            launched = snapshot;
    };
    timer.onUpdate = [&](const ProcessSnapshot& snapshot) {
        require(std::this_thread::get_id() == caller, "Update callback ran outside the caller thread");
        updates.push_back(snapshot);
    };
    const auto timed = runner.run(periodic, timer);
    checkSuccess(timed);
    require(states == naturalStates && launched.pid == timed.pid && launched.threadId == timed.threadId,
            "Incorrect state transitions or launch event");
    require(updates.size() >= 2, "Too few live samples");
    double previous = launched.elapsedMs;
    for (const auto& update : updates)
    {
        require(update.state == Running && update.pid == timed.pid && update.threadId == timed.threadId &&
                update.elapsedMs > previous && update.elapsedMs <= timed.elapsedMs,
                "Update time or process identity was incorrect");
        previous = update.elapsedMs;
    }

    test = "T16";
    states.clear();
    double terminalTime = -1;
    ProcessCallbacks delayedOutput;
    delayedOutput.onStdout = [](std::string_view) { std::this_thread::sleep_for(600ms); };
    delayedOutput.onStateChanged = [&](const ProcessSnapshot& snapshot) {
        observeState(snapshot);
        if (snapshot.state == Finished)
            terminalTime = snapshot.elapsedMs;
    };
    const auto start = Clock::now();
    const auto frozen = runner.run(configFor(L"--last"), delayedOutput);
    const auto wall = Clock::now() - start;
    checkSuccess(frozen);
    require(terminalTime == frozen.elapsedMs && states == naturalStates &&
            wall - std::chrono::duration<double, std::milli>(terminalTime) > 250ms,
            "The terminal time did not match the result or included pipe drain");

    test = "T17";
    states.clear();
    std::stop_source externalStop;
    std::string ready;
    UniqueHandle child;
    ProcessCallbacks stopOnOutput;
    stopOnOutput.onStdout = [&](std::string_view bytes) {
        ready.append(bytes);
        if (ready == "ready\r\n")
            externalStop.request_stop();
    };
    stopOnOutput.onStateChanged = [&](const ProcessSnapshot& snapshot) {
        observeState(snapshot);
        if (snapshot.state == Running)
        {
            child = UniqueHandle(OpenProcess(SYNCHRONIZE, FALSE, snapshot.pid));
            require(child.valid(), "Could not open the child for observation");
        }
        if (snapshot.state == Stopped)
            require(WaitForSingleObject(child.get(), 0) == WAIT_OBJECT_0,
                    "Stopped was reported before Windows confirmed exit");
    };
    checkStopped(runner.run(longRun, stopOnOutput, externalStop.get_token()));
    require(ready == "ready\r\n" && states == stoppedStates,
            "Stop from the reader lost output or emitted incorrect states");
    child.reset();

    test = "T18";
    states.clear();
    std::stop_source repeatStop;
    ProcessCallbacks repeated;
    repeated.onStateChanged = [&](const ProcessSnapshot& snapshot) {
        observeState(snapshot);
        if (snapshot.state == Running)
            require(repeatStop.request_stop() && !repeatStop.request_stop(),
                    "Repeated requests did not share one stop state");
        if (snapshot.state == Stopping)
            require(!repeatStop.request_stop(), "Stopping accepted a duplicate request");
    };
    checkStopped(runner.run(longRun, repeated, repeatStop.get_token()));
    require(states == stoppedStates, "Stop emitted duplicate transitions");

    test = "T19";
    states.clear();
    std::stop_source duringStart;
    ProcessCallbacks stopOnStart;
    stopOnStart.onStateChanged = [&](const ProcessSnapshot& snapshot) {
        observeState(snapshot);
        if (snapshot.state == Starting)
        {
            require(snapshot.pid == 0, "Starting reported a child prematurely");
            duringStart.request_stop();
        }
    };
    checkStopped(runner.run(longRun, stopOnStart, duringStart.get_token()));
    require(states == stoppedStates, "A stop request during launch was lost");
    auto missing = quick;
    missing.executable += L".missing";
    states.clear();
    const auto unavailable = runner.run(missing, stopOnStart, duringStart.get_token());
    require(!unavailable.completed && unavailable.state == Failed &&
            unavailable.errorCode == ERROR_FILE_NOT_FOUND &&
            states == std::vector{Starting, Failed}, "A stop request hid a launch failure");

    test = "T20";
    states.clear();
    ProcessCallbacks trace;
    trace.onStateChanged = observeState;
    checkSuccess(runner.run(quick, trace));
    require(states == naturalStates, "The short run skipped or repeated a state");

    test = "T21";
    states.clear();
    std::stop_source atExit;
    ProcessCallbacks stopAtExit;
    stopAtExit.onStateChanged = [&](const ProcessSnapshot& snapshot) {
        observeState(snapshot);
        if (snapshot.state == Running)
        {
            UniqueHandle exited(OpenProcess(SYNCHRONIZE, FALSE, snapshot.pid));
            // Arrange Stop deterministically at the boundary, before the
            // controller handles the already-signaled process object.
            require(exited.valid() && WaitForSingleObject(exited.get(), 3000) == WAIT_OBJECT_0,
                    "Could not arrange the process-exit race");
            atExit.request_stop();
        }
    };
    checkSuccess(runner.run(configFor(L"--exit-cancelled"), stopAtExit, atExit.get_token()),
                 ERROR_CANCELLED);
    require(states == naturalStates, "Stop overrode an already completed process");

    const auto stopFlood = [&](const wchar_t* mode, bool stdoutExpected, bool stderrExpected) {
        std::atomic_size_t stdoutBytes{0};
        std::atomic_size_t stderrBytes{0};
        std::stop_source floodStop;
        const auto enoughOutput = [&] {
            constexpr std::size_t threshold = 65536;
            return (!stdoutExpected || stdoutBytes.load() >= threshold) &&
                   (!stderrExpected || stderrBytes.load() >= threshold);
        };
        ProcessCallbacks flood;
        flood.onStdout = [&](std::string_view bytes) {
            stdoutBytes.fetch_add(bytes.size());
            if (enoughOutput())
                floodStop.request_stop();
        };
        flood.onStderr = [&](std::string_view bytes) {
            stderrBytes.fetch_add(bytes.size());
            if (enoughOutput())
                floodStop.request_stop();
        };
        checkStopped(runner.run(configFor(mode), flood, floodStop.get_token()));
        require(enoughOutput() && (stdoutBytes != 0) == stdoutExpected &&
                (stderrBytes != 0) == stderrExpected, "Expected sustained output before Stop");
    };

    test = "T22";
    stopFlood(L"--flood-stdout", true, false);
    test = "T23";
    stopFlood(L"--flood-stderr", false, true);
    test = "T24";
    stopFlood(L"--flood-both", true, true);

    test = "T25";
    checkText(capture(runner, configFor(L"--last")), "last stdout bytes", "last stderr bytes");
    std::stop_source newStop;
    newStop.request_stop();
    checkStopped(runner.run(longRun, {}, newStop.get_token()));
    checkSuccess(runner.run(quick));

    test = "T26";
    std::this_thread::sleep_for(40ms);
    const DWORD beforeStops = handleCount();
    for (int i = 0; i < 32; ++i)
    {
        std::stop_source source;
        source.request_stop();
        checkStopped(runner.run(longRun, {}, source.get_token()));
    }
    std::this_thread::sleep_for(40ms);
    require(handleCount() == beforeStops, "Handle count changed after repeated forced stops");

    test = "T27";
    states.clear();
    int calls = 0;
    ProcessCallbacks throwsOnUpdate;
    throwsOnUpdate.onStateChanged = observeState;
    throwsOnUpdate.onUpdate = [&](const ProcessSnapshot&) {
        ++calls;
        throw std::runtime_error("Update callback failed");
    };
    const auto updateFailure = runner.run(periodic, throwsOnUpdate);
    require(calls == 1 && updateFailure.completed && states == naturalStates &&
            updateFailure.state == Finished && updateFailure.errorCode == ERROR_UNHANDLED_EXCEPTION &&
            updateFailure.errorOperation == L"onUpdate callback", "Update exception was mishandled");

    int stateCalls = 0;
    int updateCalls = 0;
    ProcessCallbacks throwsOnState;
    throwsOnState.onStateChanged = [&](const ProcessSnapshot&) {
        ++stateCalls;
        throw std::runtime_error("State callback failed");
    };
    throwsOnState.onUpdate = [&](const ProcessSnapshot&) { ++updateCalls; };
    const auto stateFailure = runner.run(periodic, throwsOnState);
    require(stateCalls == 1 && updateCalls >= 2 && stateFailure.completed &&
            stateFailure.state == Finished && stateFailure.errorCode == ERROR_UNHANDLED_EXCEPTION &&
            stateFailure.errorOperation == L"onStateChanged callback", "State exception was mishandled");

    test = "T28";
    checkSuccess(runner.run(configFor(L"--both")));
    std::cout << "T15-T28 passed.\n";

    if (cliPath)
    {
        test = "T29";
        const auto cli = std::filesystem::absolute(cliPath);
        // The outer runner gives the CLI NUL stdin and redirected output.
        const auto nonInteractive = capture(runner, {cli, cli.parent_path(),
                                                   {executable.wstring(), L"--periodic"}});
        checkSuccess(nonInteractive.result);
        require(nonInteractive.out.starts_with("first\r\nthird\r\n[BuildScope] Status: Finished\r\n") &&
                nonInteractive.out.find("Execution time: ") != std::string::npos &&
                nonInteractive.out.find("\r\nCPU\r\n") != std::string::npos &&
                nonInteractive.out.find("\r\nMemory\r\n") != std::string::npos &&
                nonInteractive.out.find("\r\nI/O (OS-accounted)\r\n") != std::string::npos &&
                nonInteractive.err == "second\r\n", "Noninteractive CLI output changed unexpectedly");
        std::cout << "T29 passed.\n";
    }
    else
    {
        std::cout << "T29 requires the path to BuildScope.exe as the second argument.\n";
    }
}
}

int wmain(int argc, wchar_t* argv[])
{
    if (argc < 2 || argc > 3)
    {
        std::cerr << "Usage: process_runner_tests.exe <test child path with spaces> [BuildScope.exe]\n";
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

        testLifecycle(runner, executable, argc == 3 ? argv[2] : nullptr, test);
    }
    catch (const std::exception& error)
    {
        std::cerr << test << " failed. " << error.what() << '\n';
        return 1;
    }
    return 0;
}
