#include "codegen/backend.hpp"

#include "codegen/emitter.hpp"
#include "codegen/linker.hpp"
#include "codegen/lowering.hpp"
#include "dialect/splav_dialect.hpp"
#include "support/file_io.hpp"
#include "support/utf8_path.hpp"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Target/LLVMIR/Dialect/Builtin/BuiltinToLLVMIRTranslation.h"
#include "mlir/Target/LLVMIR/Dialect/LLVMIR/LLVMToLLVMIRTranslation.h"
#include "mlir/Target/LLVMIR/Export.h"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/TargetParser/Host.h"

#include <memory>
#include <system_error>

namespace splav::codegen
{

namespace
{

std::unique_ptr<llvm::TargetMachine> hostMachine(unsigned optimization, std::string& error)
{
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    const llvm::Triple triple(llvm::sys::getDefaultTargetTriple());
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, error);
    if (target == nullptr)
    {
        return nullptr;
    }
    const auto level = optimization == 0 ? llvm::CodeGenOptLevel::None : llvm::CodeGenOptLevel::Default;
    return std::unique_ptr<llvm::TargetMachine>(target->createTargetMachine(
        triple, "generic", "", llvm::TargetOptions(), llvm::Reloc::PIC_, std::nullopt, level));
}

void optimize(llvm::Module& module, llvm::TargetMachine& machine, unsigned optimization)
{
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager components;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes(&machine);
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(components);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, components, modules);
    llvm::ModulePassManager pipeline = optimization == 0
        ? passes.buildO0DefaultPipeline(llvm::OptimizationLevel::O0)
        : passes.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2);
    pipeline.run(module, modules);
}

std::string writeOutput(const std::filesystem::path& path, std::string_view contents)
{
    return writeFile(path, contents) ? std::string() : "не записывается файл «" + utf8FromPath(path) + "»";
}

std::string produce(llvm::Module& module, llvm::TargetMachine& machine, const Options& options)
{
    if (options.artifact == Artifact::LlvmIr)
    {
        std::string text;
        llvm::raw_string_ostream stream(text);
        module.print(stream, nullptr);
        return writeOutput(options.output, text);
    }
    llvm::SmallVector<char, 0> buffer;
    llvm::raw_svector_ostream stream(buffer);
    llvm::legacy::PassManager passes;
    if (machine.addPassesToEmitFile(passes, stream, nullptr, llvm::CodeGenFileType::ObjectFile))
    {
        return "цель не умеет писать объектные файлы";
    }
    passes.run(module);
    const std::string_view bytes(buffer.data(), buffer.size());
    if (options.artifact == Artifact::Object)
    {
        return writeOutput(options.output, bytes);
    }
    std::filesystem::path object = options.output;
#ifdef _WIN32
    object += u8".obj";
#else
    object += u8".o";
#endif
    if (std::string failed = writeOutput(object, bytes); !failed.empty())
    {
        return failed;
    }
    const std::string failed = link(object, options.output);
    std::error_code error;
    std::filesystem::remove(object, error);
    return failed;
}

}

bool available()
{
    return true;
}

Result build(const tp::Program& program, const std::string& entryModule, const Locator& locate, const Options& options)
{
    Result result;
    mlir::MLIRContext context(mlir::MLIRContext::Threading::DISABLED);
    context.loadDialect<dialect::SplavDialect, mlir::func::FuncDialect, mlir::arith::ArithDialect,
        mlir::cf::ControlFlowDialect, mlir::LLVM::LLVMDialect>();
    mlir::registerBuiltinDialectTranslation(context);
    mlir::registerLLVMDialectTranslation(context);
    std::string diagnostics;
    mlir::ScopedDiagnosticHandler handler(&context, [&](mlir::Diagnostic& diagnostic)
    {
        diagnostics += "\n" + diagnostic.str();
        return mlir::success();
    });
    Emitted emitted = emit(context, program, entryModule, locate);
    result.unsupported = std::move(emitted.failures);
    result.error = std::move(emitted.error);
    if (!result.succeeded())
    {
        return result;
    }
    if (mlir::failed(mlir::verify(*emitted.module)))
    {
        result.error = "внутренняя ошибка: неверный модуль splav" + diagnostics;
        return result;
    }
    if (options.artifact == Artifact::Mlir)
    {
        std::string text;
        llvm::raw_string_ostream stream(text);
        emitted.module->print(stream);
        result.error = writeOutput(options.output, text);
        return result;
    }
    if (!lowerToLlvm(*emitted.module))
    {
        result.error = "внутренняя ошибка: модуль не понижается в LLVM" + diagnostics;
        return result;
    }
    llvm::LLVMContext llvmContext;
    const std::unique_ptr<llvm::Module> module = mlir::translateModuleToLLVMIR(*emitted.module, llvmContext);
    if (module == nullptr)
    {
        result.error = "внутренняя ошибка: модуль не переводится в LLVM IR" + diagnostics;
        return result;
    }
    const std::unique_ptr<llvm::TargetMachine> machine = hostMachine(options.optimization, result.error);
    if (machine == nullptr)
    {
        return result;
    }
    module->setTargetTriple(machine->getTargetTriple());
    module->setDataLayout(machine->createDataLayout());
    optimize(*module, *machine, options.optimization);
    result.error = produce(*module, *machine, options);
    return result;
}

}
