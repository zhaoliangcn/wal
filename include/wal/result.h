#pragma once
// result.h —— 轻量错误传播类型（C++17）
#include <string>
#include <utility>

template <typename T>
class Result {
public:
    static Result Ok(T value) { return Result(std::move(value), {}); }
    static Result Err(std::string msg) { return Result({}, std::move(msg)); }

    bool ok() const noexcept { return error_.empty(); }
    const std::string& error() const noexcept { return error_; }
    T& value() { return value_; }
    const T& value() const { return value_; }

private:
    Result(T value, std::string err)
        : value_(std::move(value)), error_(std::move(err)) {}

    T value_{};
    std::string error_;
};

// void 特化
class Status {
public:
    static Status Ok() { return Status({}); }
    static Status Err(std::string msg) { return Status(std::move(msg)); }

    bool ok() const noexcept { return error_.empty(); }
    const std::string& error() const noexcept { return error_; }

private:
    explicit Status(std::string err) : error_(std::move(err)) {}
    std::string error_;
};
