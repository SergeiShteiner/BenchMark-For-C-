#pragma once

#include <windows.h>
#include <utility>

class UniqueHandle
{
private:
    HANDLE handle_ = nullptr;

public:
    // Конструктор
    explicit UniqueHandle(HANDLE handle = nullptr) noexcept
        : handle_(handle)
    {
    }

    // Деструктор
    ~UniqueHandle()
    {
        reset();
    }

    // Запрет копирования
    UniqueHandle(const UniqueHandle&) = delete;

    UniqueHandle& operator=(const UniqueHandle&) = delete;

    // Конструктор перемещения
    UniqueHandle(UniqueHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr))
    {
    }

    // Оператор перемещающего присваивания
    UniqueHandle& operator=(UniqueHandle&& other) noexcept
    {
        if (this != &other)
        {
            reset();

            handle_ = std::exchange(other.handle_, nullptr);
        }

        return *this;
    }

    // Получение дескриптора
    HANDLE get() const noexcept
    {
        return handle_;
    }

    // Проверка валидности
    bool valid() const noexcept
    {
        return handle_ != nullptr &&
               handle_ != INVALID_HANDLE_VALUE;
    }

    // Освобождение ресурса
    void reset() noexcept
    {
        if (valid())
        {
            CloseHandle(handle_);
        }

        handle_ = nullptr;
    }
};
