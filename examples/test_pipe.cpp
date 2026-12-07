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
    if (!CreatePipe(&readHandle, &writeHandle, nullptr, 0))
        return fail("CreatePipe", GetLastError());

    UniqueHandle pipeRead(readHandle);
    UniqueHandle pipeWrite(writeHandle);

    constexpr std::string_view message = "Hello through an anonymous pipe!\n";
    DWORD written = 0;
    if (!WriteFile(pipeWrite.get(), message.data(), static_cast<DWORD>(message.size()),
                   &written, nullptr))
        return fail("WriteFile", GetLastError());
    if (written != message.size())
        return fail("WriteFile (short write)", ERROR_WRITE_FAULT);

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
                return 0;
            return fail("ReadFile", error);
        }

        std::cout.write(buffer.data(), count);
    }
}
