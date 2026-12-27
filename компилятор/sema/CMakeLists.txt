add_library(splav_sema STATIC
    checker.cpp
    coverage.cpp
    declarations.cpp
    layout.cpp
    literal_fold.cpp
    memory/ast.cpp
    memory/body.cpp
    memory/check.cpp
    memory/dump.cpp
    memory/expressions.cpp
    memory/program.cpp
    memory/solver.cpp
    memory/suspension.cpp
    memory/types.cpp
    names.cpp
    naming.cpp
    program.cpp
    report.cpp
    syntax_view.cpp
    types.cpp
)
target_link_libraries(splav_sema PUBLIC splav_support splav_syntax splav_unicode)
