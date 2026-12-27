#pragma once

#include "codegen/failure.hpp"
#include "tp/tp.hpp"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace splav::codegen
{

struct Variants
{
    uint64_t tagBytes = 1;
    std::vector<std::vector<uint64_t>> offsets;
    std::vector<std::vector<TypePtr>> payload;
};

struct Sequence
{
    mlir::Value data;
    mlir::Value count;
};

class Emitter
{
public:
    Emitter(mlir::MLIRContext& context, const tp::Program& program, const Locator& locate);

    std::string run(const std::string& entryModule, mlir::ModuleOp target);
    std::vector<Failure> takeFailures();

private:
    struct Loop
    {
        std::string label;
    };

    void report(uint32_t offset, const std::string& message);
    mlir::Value unsupported(const tp::Node& node, const std::string& message);
    mlir::func::FuncOp require(const tp::Function& item);
    void emitEntryPoint(const tp::Function& item, mlir::func::FuncOp entry);
    void emitFunction(const tp::Function& item, mlir::func::FuncOp operation);
    mlir::LLVM::LLVMFuncOp runtime(llvm::StringRef name, llvm::ArrayRef<mlir::Type> parameters, mlir::Type result);
    void callRuntime(llvm::StringRef name, llvm::ArrayRef<mlir::Value> arguments);
    mlir::Value callRuntime(llvm::StringRef name, llvm::ArrayRef<mlir::Value> arguments, mlir::Type result);
    mlir::Value text(const std::string& value);
    std::string place(const tp::Node& node) const;
    mlir::StringAttr placeAttribute(const tp::Node& node);

    static bool isVoid(const TypePtr& type);
    static bool niche(const TypePtr& type);
    static bool isAggregate(const TypePtr& type);
    static bool isSequence(const TypePtr& type);
    static bool isInteger(const TypePtr& type);
    static bool isFloat(const TypePtr& type);
    static bool isSigned(const TypePtr& type);
    mlir::Type scalarType(const TypePtr& type);
    mlir::Type requiredType(const TypePtr& type, uint32_t offset);
    bool supported(const TypePtr& type);
    Layout layout(const TypePtr& type) const;
    uint64_t stride(const TypePtr& type) const;
    const tp::TypeEntry* entry(const TypePtr& type) const;
    std::optional<Variants> variants(const TypePtr& type) const;
    std::vector<uint64_t> tupleOffsets(const TypePtr& type) const;

    mlir::Type pointerType();
    mlir::Value integer(mlir::Type type, uint64_t bits);
    mlir::Value word(uint64_t value);
    mlir::Value truth(bool value);
    mlir::Value null();
    mlir::Value allocateBytes(Layout shape);
    mlir::Value allocate(const TypePtr& type, uint32_t offset);
    mlir::Value allocateScalar(mlir::Type type);
    mlir::Value load(mlir::Type type, mlir::Value address);
    void store(mlir::Value value, mlir::Value address);
    mlir::Value at(mlir::Value base, uint64_t bytes);
    mlir::Value at(mlir::Value base, mlir::Value bytes);
    void copyBytes(mlir::Value destination, mlir::Value source, uint64_t size);
    void zeroBytes(mlir::Value destination, uint64_t size);
    mlir::Value loadValue(mlir::Value address, const TypePtr& type, uint32_t offset);
    void storeValue(mlir::Value destination, mlir::Value value, const TypePtr& type);
    mlir::Value temporary(mlir::Value value, const TypePtr& type, uint32_t offset);
    mlir::Value fatPointer(mlir::Value data, mlir::Value length);
    mlir::Value dataOf(mlir::Value fat);
    mlir::Value lengthOf(mlir::Value fat);
    mlir::Value slot(uint32_t id, uint32_t offset);
    bool terminated() const;
    void diverge();

    std::optional<mlir::Value> expression(const tp::Node& node);
    mlir::Value required(const tp::Node& node);
    mlir::Value address(const tp::Node& node);
    static bool isPlace(const tp::Node& node);
    mlir::Value literal(const tp::Node& node);
    mlir::Value stringLiteral(const std::string& value);
    std::optional<mlir::Value> constant(const tp::Node& node);
    std::optional<mlir::Value> call(const tp::Node& node);
    std::optional<mlir::Value> intrinsic(const tp::Node& node, const tp::Function& callee);
    mlir::Value currentRegion(uint32_t offset);
    mlir::Value arithmetic(
        const tp::Node& node, const TypePtr& type, const TypePtr& amount, mlir::Value left, mlir::Value right);
    mlir::Value floatArithmetic(const tp::Node& node, mlir::Value left, mlir::Value right);
    mlir::Value checkedArithmetic(const tp::Node& node);
    mlir::Value negation(const tp::Node& node);
    mlir::Value comparison(const tp::Node& node);
    static bool unitVariant(const tp::Node& node);
    mlir::Value holdsVariant(mlir::Value value, const TypePtr& type, uint32_t index, uint32_t offset);
    mlir::Value compareScalars(tp::Operator operation, const TypePtr& type, mlir::Value left, mlir::Value right);
    mlir::Value equalValues(mlir::Value left, mlir::Value right, const TypePtr& type, uint32_t offset);
    mlir::Value equalElements(
        mlir::Value left, mlir::Value right, mlir::Value count, const TypePtr& element, uint32_t offset);
    mlir::Value logical(const tp::Node& node);
    mlir::Value cast(const tp::Node& node);
    std::optional<mlir::Value> conversion(const tp::Node& node);
    std::optional<mlir::Value> attempt(const tp::Node& node);
    bool printing(const tp::Node& node) const;
    void print(const tp::Node& call, uint32_t stream);
    void printValue(const tp::Node& source, mlir::Value value);
    mlir::Value widened(mlir::Value value, bool signExtend, unsigned width);

    mlir::Value structure(const tp::Node& node);
    mlir::Value tuple(const tp::Node& node);
    mlir::Value array(const tp::Node& node);
    mlir::Value variant(const tp::Node& node);
    mlir::Value makeVariant(
        const TypePtr& type, uint32_t index, const std::vector<mlir::Value>& payload, uint32_t offset);
    mlir::Value fieldAddress(mlir::Value base, const TypePtr& type, uint32_t index, uint32_t offset);
    Sequence sequence(const tp::Node& base);
    mlir::Value elementAddress(const tp::Node& node);
    mlir::Value split(const tp::Node& node);
    mlir::Value slice(const tp::Node& node);
    std::optional<mlir::Value> length(const tp::Node& node);
    mlir::Value membership(const tp::Node& node);

    mlir::Value test(const tp::Node& pattern, mlir::Value address, const TypePtr& type);
    void assignPart(const tp::Node& place, mlir::Value source, const TypePtr& type);
    void bind(const tp::Node& pattern, mlir::Value address, const TypePtr& type);
    static bool binds(const tp::Node& pattern);
    mlir::Value conjunction(mlir::Value first, const std::function<mlir::Value()>& second);
    std::optional<mlir::Value> match(const tp::Node& node);
    mlir::Value matches(const tp::Node& node);
    void destructure(const tp::Node& node);

    void statement(const tp::Node& node);
    void block(const tp::Node& node);
    void cleanups(const std::vector<uint32_t>& ids);
    void returning(const tp::Node& node);
    void leave(std::optional<mlir::Value> result, const std::vector<uint32_t>& ids);
    void jump(const tp::Node& node);
    bool inside(mlir::Region& region, const std::function<void()>& fill);
    void branch(mlir::Value condition, const std::function<void()>& then, const std::function<void()>& otherwise);
    void when(mlir::Value condition, const std::function<void()>& then);
    void conditional(const tp::Node& node);
    void whileLoop(const tp::Node& node);
    void countedLoop(const std::string& label, mlir::Value first, mlir::Value last, const TypePtr& type, bool inclusive,
        const std::function<void(mlir::Value)>& body);
    void rangeLoop(const tp::Node& node);
    void elementLoop(const tp::Node& node);
    void iteratorLoop(const tp::Node& node);
    bool enumerationLoop(const tp::Node& node);
    void regionBlock(const tp::Node& node);

    mlir::MLIRContext& context;
    const tp::Program& program;
    const Locator& locate;
    mlir::OpBuilder builder;
    mlir::Location location;
    mlir::ModuleOp module;
    mlir::Block* frame = nullptr;
    std::map<std::string, const tp::Function*> functions;
    std::map<std::string, const tp::Constant*> constants;
    std::map<std::string, mlir::LLVM::GlobalOp> texts;
    std::vector<std::pair<const tp::Function*, mlir::func::FuncOp>> pending;
    std::vector<mlir::Value> slots;
    std::vector<Loop> loops;
    std::set<std::string> comparing;
    std::vector<mlir::Value> regions;
    std::map<uint32_t, mlir::Value> regionCleanups;
    mlir::Value resultAddress;
    std::vector<Failure> failures;
    const tp::Function* current = nullptr;
};

}
