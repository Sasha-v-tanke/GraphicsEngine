if (NOT GRAPHICS_ENGINE_BINARY_DIR OR NOT GRAPHICS_ENGINE_SOURCE_DIR)
    message(FATAL_ERROR "Missing Scene installed-consumer paths")
endif ()

set(root "${GRAPHICS_ENGINE_BINARY_DIR}/scene-identity-package-test")
set(prefix "${root}/install")
set(build "${root}/consumer")
set(consumerSanitizers)
if (GRAPHICS_ENGINE_ENABLE_ASAN)
    list(APPEND consumerSanitizers address)
endif ()
if (GRAPHICS_ENGINE_ENABLE_UBSAN)
    list(APPEND consumerSanitizers undefined)
endif ()
set(consumerConfigureArguments)
if (consumerSanitizers)
    list(JOIN consumerSanitizers "," consumerSanitizerFlags)
    list(APPEND consumerConfigureArguments
        "-DCMAKE_CXX_FLAGS=-fsanitize=${consumerSanitizerFlags} -fno-omit-frame-pointer"
        "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=${consumerSanitizerFlags}")
endif ()
file(REMOVE_RECURSE "${root}")
set(config)
set(ctestConfig)
if (GRAPHICS_ENGINE_TEST_CONFIG)
    list(APPEND config --config "${GRAPHICS_ENGINE_TEST_CONFIG}")
    list(APPEND ctestConfig -C "${GRAPHICS_ENGINE_TEST_CONFIG}")
endif ()

execute_process(
    COMMAND "${CMAKE_COMMAND}" --install "${GRAPHICS_ENGINE_BINARY_DIR}" --prefix "${prefix}" ${config}
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if (NOT result EQUAL 0)
    message(FATAL_ERROR "Scene identity installation failed:\n${output}\n${error}")
endif ()

execute_process(
    COMMAND "${CMAKE_COMMAND}"
        -S "${GRAPHICS_ENGINE_SOURCE_DIR}/scene/test/consumer"
        -B "${build}"
        "-DCMAKE_PREFIX_PATH=${prefix}"
        "-DCMAKE_CXX_STANDARD=23"
        ${consumerConfigureArguments}
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if (NOT result EQUAL 0)
    message(FATAL_ERROR "Scene identity installed configuration failed:\n${output}\n${error}")
endif ()

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${build}" ${config}
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if (NOT result EQUAL 0)
    message(FATAL_ERROR "Scene identity installed build failed:\n${output}\n${error}")
endif ()

execute_process(
    COMMAND ctest --test-dir "${build}" --output-on-failure ${ctestConfig}
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if (NOT result EQUAL 0)
    message(FATAL_ERROR "Scene identity installed run failed:\n${output}\n${error}")
endif ()
