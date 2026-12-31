#pragma once

#include <string>
#include <utility>

namespace lvp {

enum class ErrorCode {
    Ok = 0,
    InvalidArgument,
    InvalidState,
    BufferFull,
    WouldBlock,
    WouldWait,
    Timeout,
    OutOfMemory,
    Closed,
    SrtError,
    Internal,
    NotSupported,
};

struct Error {
    ErrorCode code = ErrorCode::Ok;
    std::string message;

    bool ok() const noexcept { return code == ErrorCode::Ok; }
};

inline Error makeError(ErrorCode code, std::string message) {
    return Error{code, std::move(message)};
}

template <typename T>
class Result {
public:
    Result(T value) : has_value_(true), value_(std::move(value)) {}
    Result(Error error) : has_value_(false), error_(std::move(error)) {}

    bool hasValue() const noexcept { return has_value_; }
    explicit operator bool() const noexcept { return has_value_; }

    T& value() & { return value_; }
    const T& value() const& { return value_; }
    T&& value() && { return std::move(value_); }

    const Error& error() const noexcept { return error_; }

private:
    bool has_value_ = false;
    T value_{};
    Error error_{};
};

template <>
class Result<void> {
public:
    Result() : error_{} {}
    Result(Error error) : error_(std::move(error)) {}

    bool hasValue() const noexcept { return error_.ok(); }
    explicit operator bool() const noexcept { return error_.ok(); }
    const Error& error() const noexcept { return error_; }

private:
    Error error_{};
};

}  // namespace lvp
