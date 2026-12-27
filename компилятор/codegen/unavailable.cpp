#include "codegen/backend.hpp"

namespace splav::codegen
{

bool available()
{
    return false;
}

Result build(const tp::Program&, const std::string&, const Locator&, const Options&)
{
    Result result;
    result.error = "этот `сплав` собран без MLIR: нужна сборка пресетом `mlir`";
    return result;
}

}
