#pragma once

#include "sema/comptime.hpp"
#include "sema/program.hpp"
#include "tp/tp.hpp"

#include <memory>

namespace splav::tp
{

Program build(std::shared_ptr<splav::Program> program, Module& entry, const EvaluatorFactory& evaluators);

}
