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
    void splav_rt_print_float(double value, std::uint32_t single);
    std::int32_t splav_rt_compare_text(
        const char* left, std::uint64_t leftSize, const char* right, std::uint64_t rightSize);
    void* splav_rt_region_create();
    void* splav_rt_region_allocate(
        void* region, std::uint64_t count, std::uint64_t stride, std::uint64_t alignment, const char* place);
    void splav_rt_region_release(void* region);
    void* splav_rt_unique_new(std::uint64_t size, std::uint64_t alignment, const char* place);
    void splav_rt_unique_free(void* data);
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
    [[noreturn]] void splav_rt_panic_cast_magnitude(
        std::uint64_t magnitude, std::uint32_t negative, const char* type, const char* place);
    [[noreturn]] void splav_rt_panic_float_range(
        double value, std::uint32_t single, const char* type, const char* place);
    [[noreturn]] void splav_rt_panic_index(std::uint64_t index, std::uint64_t length, const char* place);
    [[noreturn]] void splav_rt_panic_split(std::uint64_t middle, std::uint64_t length, const char* place);
    [[noreturn]] void splav_rt_panic_bounds(
        std::uint64_t from, std::uint64_t to, std::uint64_t length, const char* place);
}
