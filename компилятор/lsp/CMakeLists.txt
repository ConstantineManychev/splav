add_library(splav_lsp STATIC
    analysis.cpp
    json.cpp
    positions.cpp
    server.cpp
)
target_link_libraries(splav_lsp PUBLIC splav_sema splav_interp splav_format splav_support)
