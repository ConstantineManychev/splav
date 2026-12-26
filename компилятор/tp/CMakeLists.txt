add_library(splav_tp STATIC
    builder.cpp
    constants.cpp
    dump.cpp
    layout.cpp
    limits.cpp
    validator.cpp
)
target_link_libraries(splav_tp PUBLIC splav_sema)
