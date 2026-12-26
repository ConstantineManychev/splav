#pragma once

#include "sema/checker.hpp"
#include "sema/constant.hpp"
#include "tp/tp.hpp"

#include <cstdint>

namespace splav::tp
{

bool isGrowableArray(const TypePtr& type);
Node materialize(const ConstantValue& value, const TypePtr& type, uint32_t offset, Typer& typer);

}
