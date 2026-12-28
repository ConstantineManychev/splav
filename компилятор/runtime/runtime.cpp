#include "runtime/runtime.hpp"

#include "support/file_io.hpp"
#include "support/number_text.hpp"
#include "support/platform.hpp"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace
{

constexpr int PANIC_EXIT_CODE = 101;
constexpr std::uint32_t STANDARD_ERROR = 2;

std::string line;

struct Region
{
    std::vector<void*> blocks;
};

std::string number(std::uint64_t bits, std::uint32_t isSigned)
{
    return isSigned != 0 ? std::to_string(static_cast<std::int64_t>(bits)) : std::to_string(bits);
}

[[noreturn]] void panic(const std::string& message, const char* place)
{
    splav::writeStandardError("паника: " + message + "\n  в " + place + "\n");
    std::exit(PANIC_EXIT_CODE);
}

void appendCharacter(std::uint32_t code)
{
    const auto append = [](std::uint32_t byte) { line.push_back(static_cast<char>(byte)); };
    if (code < 0x80)
    {
        append(code);
        return;
    }
    if (code < 0x800)
    {
        append(0xC0 | (code >> 6));
    }
    else
    {
        if (code < 0x10000)
        {
            append(0xE0 | (code >> 12));
        }
        else
        {
            append(0xF0 | (code >> 18));
            append(0x80 | ((code >> 12) & 0x3F));
        }
        append(0x80 | ((code >> 6) & 0x3F));
    }
    append(0x80 | (code & 0x3F));
}

}

extern "C"
{
    void splav_rt_start()
    {
        splav::prepareStandardStreams();
    }

    void splav_rt_print_signed(std::int64_t value)
    {
        line += std::to_string(value);
    }

    void splav_rt_print_unsigned(std::uint64_t value)
    {
        line += std::to_string(value);
    }

    void splav_rt_print_bool(std::uint32_t value)
    {
        line += value != 0 ? "да" : "нет";
    }

    void splav_rt_print_char(std::uint32_t value)
    {
        appendCharacter(value);
    }

    void splav_rt_print_text(const char* data, std::uint64_t size)
    {
        line.append(data, static_cast<std::size_t>(size));
    }

    void splav_rt_print_float(double value, std::uint32_t single)
    {
        line += splav::floatText(value, single != 0);
    }

    std::int32_t splav_rt_compare_text(
        const char* left, std::uint64_t leftSize, const char* right, std::uint64_t rightSize)
    {
        const int order = std::string_view(left, static_cast<std::size_t>(leftSize))
                              .compare(std::string_view(right, static_cast<std::size_t>(rightSize)));
        return order < 0 ? -1 : (order > 0 ? 1 : 0);
    }

    void* splav_rt_region_create()
    {
        return new Region();
    }

    void* splav_rt_region_allocate(
        void* region, std::uint64_t count, std::uint64_t stride, std::uint64_t alignment, const char* place)
    {
        const bool overflowing = stride != 0 && count > (SIZE_MAX - alignment) / stride;
        void* block = overflowing ? nullptr : std::calloc(static_cast<std::size_t>(count * stride + alignment), 1);
        if (block == nullptr)
        {
            panic("память региона исчерпана", place);
        }
        static_cast<Region*>(region)->blocks.push_back(block);
        const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(block);
        return reinterpret_cast<void*>((address + alignment - 1) / alignment * alignment);
    }

    void* splav_rt_unique_new(std::uint64_t size, std::uint64_t alignment, const char* place)
    {
        const std::uint64_t header = sizeof(void*);
        const bool overflowing = size > SIZE_MAX - alignment - header;
        void* block = overflowing ? nullptr : std::calloc(static_cast<std::size_t>(size + alignment + header), 1);
        if (block == nullptr)
        {
            panic("память кучи исчерпана", place);
        }
        const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(block) + header;
        void** data = reinterpret_cast<void**>((start + alignment - 1) / alignment * alignment);
        data[-1] = block;
        return data;
    }

    void splav_rt_unique_free(void* data)
    {
        std::free(static_cast<void**>(data)[-1]);
    }

    void splav_rt_region_release(void* region)
    {
        Region* const released = static_cast<Region*>(region);
        for (void* block : released->blocks)
        {
            std::free(block);
        }
        delete released;
    }

    void splav_rt_print_end(std::uint32_t stream)
    {
        line.push_back('\n');
        if (stream == STANDARD_ERROR)
        {
            splav::writeStandardError(line);
        }
        else
        {
            splav::writeStandardOutput(line);
        }
        line.clear();
    }

    void splav_rt_panic_overflow(std::uint64_t left, std::uint64_t right, std::uint32_t isSigned, const char* operation,
        const char* type, const char* place)
    {
        panic("переполнение `" + std::string(type) + "`: " + number(left, isSigned) + " " + operation + " "
                + number(right, isSigned),
            place);
    }

    void splav_rt_panic_zero(const char* place)
    {
        panic("деление на ноль", place);
    }

    void splav_rt_panic_shift(std::uint64_t amount, std::uint32_t isSigned, const char* type, const char* place)
    {
        panic("сдвиг на " + number(amount, isSigned) + " бит для `" + type + "`", place);
    }

    void splav_rt_panic_negate(std::uint64_t value, std::uint32_t isSigned, const char* type, const char* place)
    {
        panic("переполнение `" + std::string(type) + "`: -" + number(value, isSigned), place);
    }

    void splav_rt_panic_cast(std::uint64_t value, std::uint32_t isSigned, const char* type, const char* place)
    {
        panic("`как " + std::string(type) + "`: значение " + number(value, isSigned) + " не помещается", place);
    }

    void splav_rt_panic_char(std::uint64_t value, std::uint32_t isSigned, const char* place)
    {
        panic("`как сим`: " + number(value, isSigned) + " — не скалярное значение Юникода", place);
    }

    void splav_rt_panic_cast_magnitude(
        std::uint64_t magnitude, std::uint32_t negative, const char* type, const char* place)
    {
        const std::string value = (negative != 0 ? "-" : "") + std::to_string(magnitude);
        panic("`как " + std::string(type) + "`: значение " + value + " не помещается", place);
    }

    void splav_rt_panic_float_range(double value, std::uint32_t single, const char* type, const char* place)
    {
        panic("`как " + std::string(type) + "`: " + splav::floatText(value, single != 0) + " вне диапазона", place);
    }

    void splav_rt_panic_index(std::uint64_t index, std::uint64_t length, const char* place)
    {
        panic("индекс " + std::to_string(index) + " вне среза длины " + std::to_string(length), place);
    }

    void splav_rt_panic_split(std::uint64_t middle, std::uint64_t length, const char* place)
    {
        panic("граница " + std::to_string(middle) + " вне среза длины " + std::to_string(length), place);
    }

    void splav_rt_panic_bounds(std::uint64_t from, std::uint64_t to, std::uint64_t length, const char* place)
    {
        panic("границы " + std::to_string(from) + ".." + std::to_string(to) + " вне среза длины "
                + std::to_string(length),
            place);
    }
}
