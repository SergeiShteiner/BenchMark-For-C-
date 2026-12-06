#include "ProcessRunner.hpp"
#include "../utils/UniqueHandle.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>

namespace
{
struct WinError
{
    DWORD code = ERROR_SUCCESS;
    const wchar_t* operation = L"";
};

struct Pipe
{
    UniqueHandle read;
    UniqueHandle write;

    WinError create(SECURITY_ATTRIBUTES& security)
    {
        HANDLE readHandle = nullptr;
        HANDLE writeHandle = nullptr;
        if (!CreatePipe(&readHandle, &writeHandle, &security, 0))
            return {GetLastError(), L"CreatePipe"};

        read = UniqueHandle(readHandle);
        write = UniqueHandle(writeHandle);
        if (!SetHandleInformation(read.get(), HANDLE_FLAG_INHERIT, 0))
            return {GetLastError(), L"SetHandleInformation"};

        return {};
    }
};

class HandleList
{
public:
    ~HandleList()
    {
        if (list)
            DeleteProcThreadAttributeList(list);
    }

    WinError initialize(std::array<HANDLE, 3>& handles)
    {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        const DWORD sizeError = GetLastError();
        if (sizeError != ERROR_INSUFFICIENT_BUFFER)
            return {sizeError, L"InitializeProcThreadAttributeList (size)"};

        storage_ = std::make_unique<std::byte[]>(size);
        auto* const attributes =
            reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.get());
        if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size))
            return {GetLastError(), L"InitializeProcThreadAttributeList"};

        list = attributes;
        if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       handles.data(), sizeof(HANDLE) * handles.size(),
                                       nullptr, nullptr))
            return {GetLastError(), L"UpdateProcThreadAttribute"};

        return {};
    }

    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;

private:
    std::unique_ptr<std::byte[]> storage_;
};

class PipeReader
{
public:
    WinError start(UniqueHandle pipe, const std::function<void(std::string_view)>& callback)
    {
        try
        {
            worker_ = std::jthread([this, pipe = std::move(pipe), &callback]() mutable {
                readOutput(std::move(pipe), callback);
            });
        }
        catch (const std::system_error&)
        {
            return {ERROR_NO_SYSTEM_RESOURCES, L"std::jthread"};
        }

        // Wait until the worker has published a real Win32 thread handle.
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return ready_; });
        return startupError_;
    }

    HANDLE threadHandle() const noexcept
    {
        return threadHandle_.get();
    }

    void requestDrain()
    {
        std::unique_lock lock(mutex_);
        drainRequested_ = true;

        // The worker sets blockingRead_ before entering ReadFile. If Windows
        // has not seen the request yet, wait briefly before retrying. Holding
        // the mutex prevents cancellation from reaching callback I/O.
        while (blockingRead_)
        {
            if (CancelSynchronousIo(threadHandle_.get()))
                break;

            const DWORD error = GetLastError();
            if (error != ERROR_NOT_FOUND)
                cancellationError_ = {error, L"CancelSynchronousIo"};

            changed_.wait_for(lock, std::chrono::milliseconds(1));
        }
    }

    void join()
    {
        worker_.join();
    }

    // These results are read by the caller only after join().
    WinError error() const noexcept
    {
        return captureError_.code ? captureError_ : cancellationError_;
    }

    bool mayBeIncomplete() const noexcept
    {
        return mayBeIncomplete_;
    }

private:
    void readOutput(UniqueHandle pipe, const std::function<void(std::string_view)>& callback)
    {
        // MinGW's std::jthread::native_handle() need not be a Win32 HANDLE.
        HANDLE handle = OpenThread(THREAD_TERMINATE | SYNCHRONIZE, FALSE, GetCurrentThreadId());
        const DWORD openError = handle ? ERROR_SUCCESS : GetLastError();
        {
            std::lock_guard lock(mutex_);
            threadHandle_ = UniqueHandle(handle);
            if (!handle)
                startupError_ = {openError, L"OpenThread (pipe reader)"};
            ready_ = true;
        }
        changed_.notify_one();
        if (!handle)
            return;

        std::array<char, 8192> buffer;
        bool deliver = static_cast<bool>(callback);
        const auto read = [&](DWORD size, DWORD& count) {
            if (!ReadFile(pipe.get(), buffer.data(), size, &count, nullptr))
                return GetLastError();
            return static_cast<DWORD>(ERROR_SUCCESS);
        };
        const auto emit = [&](DWORD count) {
            if (deliver && count != 0)
            {
                try
                {
                    callback(std::string_view(buffer.data(), count));
                }
                catch (...)
                {
                    // Keep the pipe flowing even if the consumer has failed.
                    captureError_ = {ERROR_UNHANDLED_EXCEPTION, L"output callback"};
                    deliver = false;
                }
            }
        };

        for (;;)
        {
            {
                std::lock_guard lock(mutex_);
                if (drainRequested_)
                    break;
                blockingRead_ = true;
            }

            DWORD count = 0;
            const DWORD error = read(static_cast<DWORD>(buffer.size()), count);
            bool draining;
            {
                std::lock_guard lock(mutex_);
                blockingRead_ = false;
                draining = drainRequested_;
            }
            if (draining)
                changed_.notify_one();

            if (error == ERROR_OPERATION_ABORTED && draining)
                break;
            if (error != ERROR_SUCCESS)
            {
                recordReadError(error, L"ReadFile");
                return;
            }

            emit(count);
        }

        // Only this worker reads the pipe. Once the child has exited, the
        // snapshot covers its remaining buffered bytes even if a descendant
        // keeps writing. Never wait for new bytes during this phase.
        DWORD remaining = 0;
        if (!PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, &remaining, nullptr))
        {
            recordReadError(GetLastError(), L"PeekNamedPipe");
            return;
        }

        while (remaining != 0)
        {
            DWORD count = 0;
            const DWORD size = std::min(remaining, static_cast<DWORD>(buffer.size()));
            const DWORD error = read(size, count);
            if (error != ERROR_SUCCESS)
            {
                recordReadError(error, L"ReadFile (drain)");
                return;
            }
            emit(count);
            remaining -= count;
        }

        // A slow callback can also use up the grace period. Warn only if EOF
        // is still unavailable after the snapshot has been fully consumed.
        if (PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, nullptr, nullptr))
            mayBeIncomplete_ = true;
        else
            recordReadError(GetLastError(), L"PeekNamedPipe");
    }

    void recordReadError(DWORD error, const wchar_t* operation)
    {
        if (error != ERROR_BROKEN_PIPE && !captureError_.code)
            captureError_ = {error, operation};
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    UniqueHandle threadHandle_;
    bool ready_ = false;
    bool drainRequested_ = false;
    bool blockingRead_ = false;
    bool mayBeIncomplete_ = false;
    WinError startupError_;
    WinError captureError_;
    WinError cancellationError_;
    std::jthread worker_; // Joins before the state above is destroyed.
};

std::wstring quoteArgument(std::wstring_view argument)
{
    std::wstring quoted = L"\"";
    std::size_t backslashes = 0;
    for (const wchar_t character : argument)
    {
        if (character == L'\\')
        {
            ++backslashes;
            continue;
        }

        // Before a quote, double the literal backslashes and escape the quote.
        quoted.append(character == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
        quoted += character;
        backslashes = 0;
    }
    quoted.append(2 * backslashes, L'\\');
    quoted += L'"';
    return quoted;
}
}

RunResult ProcessRunner::run(const ProcessConfig& config, const ProcessCallbacks& callbacks)
{
    RunResult result{};
    const auto setError = [&](WinError error, const wchar_t* stream = L"") {
        result.errorCode = error.code;
        result.errorOperation = error.operation;
        result.errorOperation += stream;
    };

    std::wstring commandLine = quoteArgument(config.executable.wstring());
    for (const auto& argument : config.arguments)
    {
        commandLine += L' ';
        commandLine += quoteArgument(argument);
    }

    // Declare the pipes after the readers. On launch/setup failure, the pipe
    // writers close before the readers' jthread destructors join.
    PipeReader stdoutReader;
    PipeReader stderrReader;
    Pipe stdoutPipe;
    Pipe stderrPipe;
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    if (const auto error = stdoutPipe.create(security); error.code)
    {
        setError(error, L" (stdout)");
        return result;
    }
    if (const auto error = stderrPipe.create(security); error.code)
    {
        setError(error, L" (stderr)");
        return result;
    }

    UniqueHandle childInput(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!childInput.valid())
    {
        const DWORD error = GetLastError();
        setError({error, L"CreateFileW (NUL)"});
        return result;
    }

    // bInheritHandles must be TRUE for std handles. The attribute list limits
    // this launch to the two pipe writers and the NUL input handle.
    std::array inherited{childInput.get(), stdoutPipe.write.get(), stderrPipe.write.get()};
    HandleList handleList;
    if (const auto error = handleList.initialize(inherited); error.code)
    {
        setError(error);
        return result;
    }

    if (const auto error = stdoutReader.start(std::move(stdoutPipe.read), callbacks.onStdout); error.code)
    {
        setError(error, L" (stdout)");
        return result;
    }
    if (const auto error = stderrReader.start(std::move(stderrPipe.read), callbacks.onStderr); error.code)
    {
        setError(error, L" (stderr)");
        return result;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = childInput.get();
    startup.StartupInfo.hStdOutput = stdoutPipe.write.get();
    startup.StartupInfo.hStdError = stderrPipe.write.get();
    startup.lpAttributeList = handleList.list;

    PROCESS_INFORMATION processInfo{};
    const auto startTime = std::chrono::steady_clock::now();
    if (!CreateProcessW(config.executable.c_str(), commandLine.data(), nullptr, nullptr, TRUE,
                        EXTENDED_STARTUPINFO_PRESENT, nullptr,
                        config.workingDirectory.empty() ? nullptr : config.workingDirectory.c_str(),
                        &startup.StartupInfo, &processInfo))
    {
        const DWORD error = GetLastError();
        setError({error, L"CreateProcessW"});
        return result;
    }

    UniqueHandle process(processInfo.hProcess);
    UniqueHandle thread(processInfo.hThread);
    result.pid = processInfo.dwProcessId;
    result.threadId = processInfo.dwThreadId;
    thread.reset();

    // EOF is observable only after every copy of the write handle is closed.
    stdoutPipe.write.reset();
    stderrPipe.write.reset();
    childInput.reset();

    WinError processError;
    if (WaitForSingleObject(process.get(), INFINITE) == WAIT_FAILED)
    {
        processError = {GetLastError(), L"WaitForSingleObject"};
    }
    else
    {
        const auto endTime = std::chrono::steady_clock::now();
        result.elapsedMs = std::chrono::duration<double, std::milli>(endTime - startTime).count();

        DWORD exitCode = 0;
        if (GetExitCodeProcess(process.get(), &exitCode))
        {
            result.exitCode = exitCode;
            result.completed = true;
        }
        else
        {
            processError = {GetLastError(), L"GetExitCodeProcess"};
        }
    }

    constexpr DWORD drainGraceMs = 200;
    const HANDLE readers[] = {stdoutReader.threadHandle(), stderrReader.threadHandle()};
    WinError drainError;
    const DWORD wait = WaitForMultipleObjects(2, readers, TRUE, drainGraceMs);
    if (wait != WAIT_OBJECT_0)
    {
        if (wait == WAIT_FAILED)
            drainError = {GetLastError(), L"WaitForMultipleObjects (pipe readers)"};

        stdoutReader.requestDrain();
        stderrReader.requestDrain();
    }
    stdoutReader.join();
    stderrReader.join();

    result.stdoutMayBeIncomplete = stdoutReader.mayBeIncomplete();
    result.stderrMayBeIncomplete = stderrReader.mayBeIncomplete();
    if (processError.code)
        setError(processError);
    else if (drainError.code)
        setError(drainError);
    else if (const auto error = stdoutReader.error(); error.code)
        setError(error, L" (stdout)");
    else if (const auto error = stderrReader.error(); error.code)
        setError(error, L" (stderr)");

    return result;
}
