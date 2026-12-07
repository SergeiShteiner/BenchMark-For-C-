#pragma once

#include <windows.h>
#include <utility>

class UniqueHandle
{
private:
    HANDLE handle_ = nullptr;

public:
    explicit UniqueHandle(HANDLE handle = nullptr) noexcept
        : handle_(handle)
    {
    }

    ~UniqueHandle()
    {
        reset();
    }

    UniqueHandle(const UniqueHandle&) = delete;

    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr))
    {
    }

    UniqueHandle& operator=(UniqueHandle&& other) noexcept
    {
        if (this != &other)
        {
            reset();

            handle_ = std::exchange(other.handle_, nullptr);
        }

        return *this;
    }

    HANDLE get() const noexcept
    {
        return handle_;
    }

    bool valid() const noexcept
    {
        return handle_ != nullptr &&
               handle_ != INVALID_HANDLE_VALUE;
    }

    void reset() noexcept
    {
        if (valid())
        {
            CloseHandle(handle_);
        }

        handle_ = nullptr;
    }
};
