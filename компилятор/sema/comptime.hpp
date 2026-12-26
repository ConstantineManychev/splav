#pragma once

#include "sema/constant.hpp"
#include "sema/declarations.hpp"
#include "sema/types.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace splav
{

struct ComptimeFrame
{
    std::string function;
    Module* module = nullptr;
    uint32_t offset = 0;
};

struct ComptimeExhaustion
{
    uint64_t budget = 0;
    std::vector<ComptimeFrame> trace;
};

class ComptimeEvaluator
{
public:
    virtual ~ComptimeEvaluator() = default;
    virtual TypePtr evaluateType(const FunctionInfo& function, const std::vector<TypePtr>& arguments) = 0;
    virtual std::optional<bool> evaluateCondition(const SyntaxNodeView& condition, Module& module,
        const std::vector<std::pair<std::string, TypePtr>>& bindings = {}) = 0;
    virtual void evaluateValue(const SyntaxNodeView& expression, Module& module) = 0;
    virtual std::optional<ConstantValue> valueOf(const SyntaxNodeView& expression, Module& module,
        const std::vector<std::pair<std::string, TypePtr>>& bindings) = 0;
    virtual std::optional<ConstantValue> constantOf(const std::string& key, Module& owner) = 0;
    virtual std::optional<ComptimeExhaustion> takeExhaustion() = 0;
};

using EvaluatorFactory = std::function<std::unique_ptr<ComptimeEvaluator>(Program&, Module&, Declarations&)>;

}
