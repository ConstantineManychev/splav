#pragma once

#include <cstdint>

extern "C"
{
    void splav_rt_start();
    void splav_rt_print_signed(std::int64_t value);
    void splav_rt_print_unsigned(std::uint64_t value);
    void splav_rt_print_bool(std::uint32_t value);
    void splav_rt_print_char(std::uint32_t value);
    void splav_rt_print_text(const char* data, std::uint64_t size);
    void splav_rt_print_end(std::uint32_t stream);
    [[noreturn]] void splav_rt_panic_overflow(std::uint64_t left, std::uint64_t right, std::uint32_t isSigned,
        const char* operation, const char* type, const char* place);
    [[noreturn]] void splav_rt_panic_zero(const char* place);
    [[noreturn]] void splav_rt_panic_shift(
        std::uint64_t amount, std::uint32_t isSigned, const char* type, const char* place);
    [[noreturn]] void splav_rt_panic_negate(
        std::uint64_t value, std::uint32_t isSigned, const char* type, const char* place);
    [[noreturn]] void splav_rt_panic_cast(
        std::uint64_t value, std::uint32_t isSigned, const char* type, const char* place);
    [[noreturn]] void splav_rt_panic_char(std::uint64_t value, std::uint32_t isSigned, const char* place);
}
