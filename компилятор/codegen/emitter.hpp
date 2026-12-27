#pragma once

#include "codegen/failure.hpp"
#include "tp/tp.hpp"

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/OwningOpRef.h"

#include <string>
#include <vector>

namespace splav::codegen
{

struct Emitted
{
    mlir::OwningOpRef<mlir::ModuleOp> module;
    std::vector<Failure> failures;
    std::string error;
};

Emitted emit(
    mlir::MLIRContext& context, const tp::Program& program, const std::string& entryModule, const Locator& locate);

}
