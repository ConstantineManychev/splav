add_library(splav_rt STATIC
    runtime.cpp
    "${PROJECT_SOURCE_DIR}/компилятор/support/file_io.cpp"
    "${PROJECT_SOURCE_DIR}/компилятор/support/number_text.cpp"
    "${PROJECT_SOURCE_DIR}/компилятор/support/platform.cpp"
)
target_include_directories(splav_rt PRIVATE "${PROJECT_SOURCE_DIR}/компилятор")
target_link_libraries(splav_rt PRIVATE splav_flags)
set_target_properties(splav_rt PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/lib")
