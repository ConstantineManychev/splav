splav_add_executable(splav_tests
    codegen_tests.cpp
    corpus.cpp
    format_tests.cpp
    interp_tests.cpp
    literal_tests.cpp
    lsp_tests.cpp
    main.cpp
    sema_tests.cpp
    support_tests.cpp
    syntax_tests.cpp
    test.cpp
    tp_tests.cpp
    unicode_tests.cpp
)
target_link_libraries(splav_tests PRIVATE splav_support splav_unicode splav_syntax splav_sema splav_interp splav_format splav_tp splav_lsp splav_mangle)

add_test(NAME юнит COMMAND splav_tests "--корень=${PROJECT_SOURCE_DIR}")

string(REPLACE "." "\\." SPLAV_VERSION_PATTERN "${SPLAV_VERSION}")
add_test(NAME сплав-версия COMMAND splav версия)
set_tests_properties(сплав-версия PROPERTIES PASS_REGULAR_EXPRESSION "^сплав ${SPLAV_VERSION_PATTERN}")
add_test(NAME сплав-version COMMAND splav version)
set_tests_properties(сплав-version PROPERTIES PASS_REGULAR_EXPRESSION "^сплав ${SPLAV_VERSION_PATTERN}")
add_test(NAME сплав-бюджет-ноль
    COMMAND splav проверить --бюджет-компил=0 корпус/злые-типы/37-бюджетКомпил.верно.спл
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
set_tests_properties(сплав-бюджет-ноль PROPERTIES PASS_REGULAR_EXPRESSION "больше нуля, получено «0»")

find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    set(SPLAV_PYTHON_CHECKS
        "проверка-грамматики|грамматика/проверка.py"
        "проверка-злых|грамматика/проверка_злых.py"
        "проверка-сочетаний|модель/проверка_сочетаний.py"
        "проверка-корпуса|модель/проверка_корпуса.py"
    )
    add_test(NAME оракул
        COMMAND Python3::Interpreter грамматика/сверка.py "--сплав=$<TARGET_FILE:splav>"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    )
    set_tests_properties(оракул PROPERTIES ENVIRONMENT "PYTHONUTF8=1" LABELS "python")

    if(SPLAV_ENABLE_MLIR)
        add_test(NAME сверка-исполнения
            COMMAND Python3::Interpreter компилятор/tests/сверка_исполнения.py "--сплав=$<TARGET_FILE:splav>"
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        )
        set_tests_properties(сверка-исполнения PROPERTIES ENVIRONMENT "PYTHONUTF8=1" LABELS "python")
    endif()

    foreach(check IN LISTS SPLAV_PYTHON_CHECKS)
        string(REPLACE "|" ";" parts "${check}")
        list(GET parts 0 name)
        list(GET parts 1 script)
        add_test(NAME ${name} COMMAND Python3::Interpreter ${script} WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
        set_tests_properties(${name} PROPERTIES ENVIRONMENT "PYTHONUTF8=1" LABELS "python")
    endforeach()
endif()
