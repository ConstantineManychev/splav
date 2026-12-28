add_library(splav_mangle STATIC
    mangle.cpp
)
target_include_directories(splav_mangle PUBLIC "${PROJECT_SOURCE_DIR}/компилятор")
target_link_libraries(splav_mangle PRIVATE splav_flags)

if(NOT SPLAV_ENABLE_MLIR)
    add_library(splav_codegen STATIC
        unavailable.cpp
    )
    target_include_directories(splav_codegen PUBLIC "${PROJECT_SOURCE_DIR}/компилятор")
    target_link_libraries(splav_codegen PRIVATE splav_flags)
    return()
endif()

include(llvm)
splav_require_pinned_mlir()

include_directories(SYSTEM ${LLVM_INCLUDE_DIRS} ${MLIR_INCLUDE_DIRS} "${PROJECT_BINARY_DIR}/compiler")
separate_arguments(SPLAV_LLVM_DEFINITIONS NATIVE_COMMAND "${LLVM_DEFINITIONS}")
add_definitions(${SPLAV_LLVM_DEFINITIONS})

llvm_map_components_to_libnames(SPLAV_LLVM_LIBRARIES
    core
    support
    passes
    target
    targetparser
    mc
    native
    nativecodegen
)

add_library(splav_codegen STATIC
    aggregates.cpp
        backend.cpp
    closures.cpp
    emitter.cpp
    expressions.cpp
    linker.cpp
    lowering.cpp
        memory.cpp
    objects.cpp
    patterns.cpp
    statements.cpp
    types.cpp
)
target_include_directories(splav_codegen PUBLIC "${PROJECT_SOURCE_DIR}/компилятор")
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    target_compile_definitions(splav_codegen PRIVATE SPLAV_LINKER_IS_MSVC)
endif()
target_compile_definitions(splav_codegen PRIVATE SPLAV_DEFAULT_LINKER="${CMAKE_CXX_COMPILER}")
add_dependencies(splav_codegen splav_dialect_generated splav_rt)
target_link_libraries(splav_codegen
    PUBLIC
    splav_support
    PRIVATE
    splav_dialect
    splav_mangle
    splav_tp
    MLIRArithDialect
    MLIRArithToLLVM
    MLIRBuiltinToLLVMIRTranslation
    MLIRControlFlowDialect
    MLIRControlFlowToLLVM
    MLIRFuncDialect
    MLIRFuncToLLVM
    MLIRLLVMDialect
    MLIRLLVMToLLVMIRTranslation
    MLIRPass
    MLIRReconcileUnrealizedCasts
    MLIRTargetLLVMIRExport
    ${SPLAV_LLVM_LIBRARIES}
)
splav_link_pinned_llvm(splav_codegen)
