set(LOOM_AI_FILES_TEST_HOST_FIXTURES "" CACHE PATH "Read-only installed host helpers from Loom-AI-LLM 6361254/tests/integration")
set(LOOM_AI_FILES_TEST_RUNTIME "" CACHE PATH "Installed Loom release runtime")
set(LOOM_AI_FILES_TEST_MODULE_BUILD "" CACHE PATH "Loom Release build with private host module libraries")
set(LOOM_AI_FILES_TEST_LLM "" CACHE FILEPATH "Loom AI LLM 0.14 plugin package")
set(LOOM_AI_FILES_TEST_PREVIOUS "" CACHE FILEPATH "Loom AI Files 0.5 plugin package")
set(LOOM_AI_FILES_TEST_PACKAGE "${CMAKE_BINARY_DIR}/loom_ai_tool_files.pluginpkg" CACHE FILEPATH "Loom AI Files 0.6 plugin package")

find_package(WorkbenchHost CONFIG REQUIRED)
find_package(PluginRuntime 0.3.0 EXACT CONFIG REQUIRED COMPONENTS Ui)
find_package(Qt5 5.15.2 EXACT CONFIG REQUIRED COMPONENTS Widgets)
find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)

foreach(helper IN ITEMS installed_host.cpp installed_chat.cpp installed_files.cpp local_wire_audit.py)
    if(NOT EXISTS "${LOOM_AI_FILES_TEST_HOST_FIXTURES}/${helper}")
        message(FATAL_ERROR "Missing read-only LLM installed helper ${helper}")
    endif()
endforeach()
foreach(module IN ITEMS qt native requests abi)
    find_library(LOOM_AI_FILES_TEST_MODULE_${module} NAMES plugin_runtime_module_${module}
        PATHS "${LOOM_AI_FILES_TEST_MODULE_BUILD}/src/module" NO_DEFAULT_PATH REQUIRED)
endforeach()

add_executable(loom_ai_files_installed_test installed_browser.cpp
    "${LOOM_AI_FILES_TEST_HOST_FIXTURES}/installed_host.cpp"
    "${LOOM_AI_FILES_TEST_HOST_FIXTURES}/installed_chat.cpp"
    "${LOOM_AI_FILES_TEST_HOST_FIXTURES}/installed_files.cpp")
target_compile_features(loom_ai_files_installed_test PRIVATE cxx_std_17)
target_include_directories(loom_ai_files_installed_test PRIVATE "${LOOM_AI_FILES_TEST_HOST_FIXTURES}")
target_link_libraries(loom_ai_files_installed_test PRIVATE
    LoomAi::Contracts PluginRuntime::Qt PluginRuntime::Ui Qt5::Widgets WorkbenchHost::ExtensionPackage
    WorkbenchHost::ConfigKernel WorkbenchHost::ConfigSession WorkbenchHost::ConfigStoreQt
    "${LOOM_AI_FILES_TEST_MODULE_qt}" "${LOOM_AI_FILES_TEST_MODULE_native}"
    "${LOOM_AI_FILES_TEST_MODULE_requests}" "${LOOM_AI_FILES_TEST_MODULE_abi}")

add_test(NAME loom_ai.installed_workspace_browser COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/browser_wire.py" "${LOOM_AI_FILES_TEST_HOST_FIXTURES}"
    $<TARGET_FILE:loom_ai_files_installed_test> "${LOOM_AI_FILES_TEST_RUNTIME}" "${LOOM_AI_FILES_TEST_LLM}"
    "${LOOM_AI_FILES_TEST_PREVIOUS}" "${LOOM_AI_FILES_TEST_PACKAGE}" "${CMAKE_BINARY_DIR}/artifacts/files-browser")
set_tests_properties(loom_ai.installed_workspace_browser PROPERTIES TIMEOUT 190 LABELS live
    RESOURCE_LOCK loom_ai_local_model ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
