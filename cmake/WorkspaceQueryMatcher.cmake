find_program(LOOM_AI_CARGO cargo REQUIRED)

set(query_crate "${CMAKE_CURRENT_SOURCE_DIR}/third_party/workspace-query")
set(query_target_dir "${CMAKE_CURRENT_BINARY_DIR}/workspace-query-rust")
set(query_triple x86_64-pc-windows-msvc)
set(query_library "${query_target_dir}/${query_triple}/release/loom_ai_query_rust.lib")
add_custom_command(OUTPUT "${query_library}"
    COMMAND "${LOOM_AI_CARGO}" build --release --locked --target ${query_triple}
            --target-dir "${query_target_dir}" --manifest-path "${query_crate}/Cargo.toml"
    DEPENDS "${query_crate}/Cargo.toml" "${query_crate}/Cargo.lock" "${query_crate}/src/lib.rs"
    VERBATIM)
add_custom_target(loom_ai_query_rust_build DEPENDS "${query_library}")
add_library(loom_ai_query_rust STATIC IMPORTED)
set_target_properties(loom_ai_query_rust PROPERTIES IMPORTED_LOCATION "${query_library}")
add_dependencies(loom_ai_query_rust loom_ai_query_rust_build)

add_library(loom_ai_query_matcher STATIC src/query_matcher.cpp)
target_include_directories(loom_ai_query_matcher PUBLIC src)
target_link_libraries(loom_ai_query_matcher PUBLIC LoomAi::Contracts
    PRIVATE loom_ai_query_rust kernel32 ntdll userenv ws2_32 dbghelp synchronization)

set(query_notices "${query_crate}/THIRD-PARTY-LICENSES.txt")
set(diff_license "${CMAKE_CURRENT_SOURCE_DIR}/third_party/diff-match-patch/LICENSE")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${query_notices}" "${diff_license}")
file(READ "${query_notices}" query_notices_text)
file(READ "${diff_license}" diff_license_text)
set(LOOM_AI_FILES_LICENSE "${CMAKE_CURRENT_BINARY_DIR}/THIRD-PARTY-LICENSES.txt")
file(WRITE "${LOOM_AI_FILES_LICENSE}" "${query_notices_text}\n=== diff-match-patch ===\n${diff_license_text}")
