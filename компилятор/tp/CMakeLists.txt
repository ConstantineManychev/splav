add_library(splav_tp STATIC
    builder.cpp
    dump.cpp
    validator.cpp
)
target_link_libraries(splav_tp PUBLIC splav_sema)
