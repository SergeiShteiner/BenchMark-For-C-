#include "../src/utils/UniqueHandle.hpp"

#include <array>
#include <iostream>
#include <string_view>

int main()
{
    const auto fail = [](const char* operation, DWORD error) {
        std::cerr << operation << " failed. Error: " << error << '\n';
        return 1;
    };

    HANDLE readHandle = nullptr;
    HANDLE writeHandle = nullptr;
    // Both endpoints stay in this process, so no inheritable handles are needed.
    if (!CreatePipe(&readHandle, &writeHandle, nullptr, 0))
        return fail("CreatePipe", GetLastError());

    UniqueHandle pipeRead(readHandle);
    UniqueHandle pipeWrite(writeHandle);

    // This small message fits in the pipe buffer. For larger transfers a
    // separate reader must drain the pipe while WriteFile is running.
    constexpr std::string_view message = "Hello through an anonymous pipe!\n";
    DWORD written = 0;
    if (!WriteFile(pipeWrite.get(), message.data(), static_cast<DWORD>(message.size()),
                   &written, nullptr))
        return fail("WriteFile", GetLastError());
    if (written != message.size())
        return fail("WriteFile (short write)", ERROR_WRITE_FAULT);

    // Without this close, the read after the last byte would block waiting
    // for a write. All copies of the write handle must be closed to see EOF.
    pipeWrite.reset();

    std::array<char, 8> buffer;
    for (;;)
    {
        DWORD count = 0;
        if (!ReadFile(pipeRead.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
                      &count, nullptr))
        {
            const DWORD error = GetLastError();
            if (error == ERROR_BROKEN_PIPE)
                return 0; // The writer is closed and all buffered bytes were read.
            return fail("ReadFile", error);
        }

        // ReadFile returns a byte count and may split the message anywhere.
        std::cout.write(buffer.data(), count);
    }
}
