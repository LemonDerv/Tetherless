#pragma once

#include <string>
#include <utility>
#include <variant>

namespace tetherless::core {

// Lightweight C++20 Result<T, E> (avoids abort-on-error pattern from ersc.dll)
template <typename T, typename E = std::string>
class Result {
public:
    static Result ok(T value) { return Result(std::move(value)); }
    static Result err(E error) { return Result(ErrorTag{}, std::move(error)); }

    [[nodiscard]] bool is_ok() const noexcept { return storage_.index() == 0; }
    [[nodiscard]] bool is_err() const noexcept { return !is_ok(); }
    [[nodiscard]] explicit operator bool() const noexcept { return is_ok(); }

    [[nodiscard]] const T& value() const& { return std::get<0>(storage_); }
    [[nodiscard]] T& value() & { return std::get<0>(storage_); }
    [[nodiscard]] T&& value() && { return std::get<0>(std::move(storage_)); }

    [[nodiscard]] const E& error() const& { return std::get<1>(storage_); }

private:
    struct ErrorTag {};

    explicit Result(T value) : storage_(std::in_place_index<0>, std::move(value)) {}
    Result(ErrorTag, E error) : storage_(std::in_place_index<1>, std::move(error)) {}

    std::variant<T, E> storage_;
};

}  // namespace tetherless::core
