function(run_checked description)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE result)
    if (NOT result STREQUAL "0")
        message(FATAL_ERROR "${description} failed: ${result}")
    endif ()
endfunction()

set(root "${ENGINE_BINARY}/renderer-photometry-installed")
file(REMOVE_RECURSE "${root}")
set(configArgs)
set(buildArgs)
set(testArgs)
if (TEST_CONFIG)
    list(APPEND configArgs "-DCMAKE_BUILD_TYPE=${TEST_CONFIG}")
    list(APPEND buildArgs --config "${TEST_CONFIG}")
    list(APPEND testArgs -C "${TEST_CONFIG}")
endif ()
set(sanitizers)
if (TEST_ASAN)
    list(APPEND sanitizers address)
endif ()
if (TEST_UBSAN)
    list(APPEND sanitizers undefined)
endif ()
if (sanitizers)
    list(JOIN sanitizers "," flags)
    list(APPEND configArgs "-DCMAKE_CXX_FLAGS=-fsanitize=${flags} -fno-omit-frame-pointer"
        "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=${flags}")
endif ()
run_checked("Install GraphicsEngine SDK" "${CMAKE_COMMAND}" --install "${ENGINE_BINARY}"
    --prefix "${root}/sdk" ${buildArgs})
run_checked("Configure public photometry consumer" "${CMAKE_COMMAND}"
    -S "${ENGINE_SOURCE}/renderer/test/light_photometry_consumer" -B "${root}/consumer"
    "-DCMAKE_PREFIX_PATH=${root}/sdk" "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF"
    "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF" ${configArgs})
run_checked("Build public photometry consumer" "${CMAKE_COMMAND}" --build "${root}/consumer" ${buildArgs})
run_checked("Run public photometry consumer" "${TEST_CTEST}" --test-dir "${root}/consumer"
    --no-tests=error --verbose ${testArgs})
