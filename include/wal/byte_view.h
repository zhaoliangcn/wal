#pragma once
// byte_view.h —— C++17 替代 std::span 的轻量只读字节视图
#include <array>
#include <cstddef>
#include <cstring>
#include <type_traits>

class ByteView {
public:
    ByteView() = default;
    ByteView(const std::byte* data, size_t size) : data_(data), size_(size) {}

    template <size_t N>
    ByteView(const std::array<std::byte, N>& arr)
        : data_(arr.data()), size_(N) {}

    const std::byte* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    const std::byte* begin() const noexcept { return data_; }
    const std::byte* end() const noexcept { return data_ + size_; }
    const std::byte& operator[](size_t i) const { return data_[i]; }

private:
    const std::byte* data_{nullptr};
    size_t size_{0};
};

// 二进制序列化辅助（C++17 无 std::bit_cast）
template <typename T>
inline T bit_cast_cxx17(const void* src) {
    static_assert(std::is_trivially_copyable<T>::value, "must be trivially copyable");
    T dst;
    std::memcpy(&dst, src, sizeof(T));
    return dst;
}
