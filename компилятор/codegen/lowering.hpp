#pragma once

#include "mlir/IR/BuiltinOps.h"

namespace splav::codegen
{

bool lowerToLlvm(mlir::ModuleOp module);

}
