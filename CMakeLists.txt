cmake_minimum_required(VERSION 3.16)
project(sof_buddy-server C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Branch profile: master -> stable, unstable -> unstable,
# experimental -> experimental. build.sh and CI pass this explicitly; a
# manual cmake run falls back to the current git branch (or stable).
set(SOF_BUDDY_PROFILE "" CACHE STRING
    "Feature profile: stable, unstable, or experimental (default: current git branch)")
if(SOF_BUDDY_PROFILE STREQUAL "")
    execute_process(
        COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_hooks.py" --print-profile
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE SOF_BUDDY_DETECTED_PROFILE
        RESULT_VARIABLE SOF_BUDDY_PROFILE_RESULT
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT SOF_BUDDY_PROFILE_RESULT EQUAL 0)
        message(FATAL_ERROR "Could not determine the feature profile")
    endif()
    set(SOF_BUDDY_PROFILE "${SOF_BUDDY_DETECTED_PROFILE}" CACHE STRING
        "Feature profile: stable, unstable, or experimental (default: current git branch)"
        FORCE)
endif()
message(STATUS "Feature profile: ${SOF_BUDDY_PROFILE}")

set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}")

# The generated headers depend on the profile, not just on detours.yaml and the
# JSON files. Persist the profile so switching branches in one build directory
# reruns the generator instead of linking experimental sources against stale
# stable headers.
set(SOF_BUDDY_PROFILE_STAMP "${GENERATED_DIR}/feature_profile.txt")
if(EXISTS "${SOF_BUDDY_PROFILE_STAMP}")
    file(READ "${SOF_BUDDY_PROFILE_STAMP}" SOF_BUDDY_PROFILE_STAMP_VALUE)
    string(STRIP "${SOF_BUDDY_PROFILE_STAMP_VALUE}" SOF_BUDDY_PROFILE_STAMP_VALUE)
else()
    set(SOF_BUDDY_PROFILE_STAMP_VALUE "")
endif()
if(NOT SOF_BUDDY_PROFILE_STAMP_VALUE STREQUAL SOF_BUDDY_PROFILE)
    file(WRITE "${SOF_BUDDY_PROFILE_STAMP}" "${SOF_BUDDY_PROFILE}\n")
endif()

set(GENERATED_SOURCES
    ${GENERATED_DIR}/generated_detours.cpp
    ${GENERATED_DIR}/generated_engine_pointers.cpp
)

set(GENERATED_HEADERS
    ${GENERATED_DIR}/generated_detours.h
    ${GENERATED_DIR}/generated_registrations.h
    ${GENERATED_DIR}/generated_engine_pointers.h
)

file(GLOB_RECURSE HOOK_JSON_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/features/*/hooks/*.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/features/*/callbacks/*.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/features/*/*/hooks/*.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/features/*/*/callbacks/*.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.json"
)

add_custom_command(
    OUTPUT ${GENERATED_SOURCES} ${GENERATED_HEADERS}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_hooks.py
            --profile "${SOF_BUDDY_PROFILE}"
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/detours.yaml
        ${HOOK_JSON_FILES}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_hooks.py
        ${SOF_BUDDY_PROFILE_STAMP}
    COMMENT "Generate detours from detours.yaml and feature hooks/callbacks JSON"
)

set(SOFPLUS_CURSOR_RULES "${CMAKE_CURRENT_SOURCE_DIR}/../sofplus-cursor-rules"
    CACHE PATH "sofplus-cursor-rules repo (command catalog)")
file(GLOB SOFPLUS_CMD_MDC CONFIGURE_DEPENDS
    "${SOFPLUS_CURSOR_RULES}/.cursor/rules/sofplus-api/commands/*.mdc")
add_custom_command(
    OUTPUT ${GENERATED_DIR}/generated_cmd_catalog.h
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_cmd_catalog.py
            -o ${GENERATED_DIR}/generated_cmd_catalog.h
            --rules ${SOFPLUS_CURSOR_RULES}
    DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_cmd_catalog.py
        ${SOFPLUS_CMD_MDC}
    COMMENT "Generate sofplus command catalog from sofplus-cursor-rules"
)
list(APPEND GENERATED_HEADERS ${GENERATED_DIR}/generated_cmd_catalog.h)

# Compile only the features the selected profile turns on.
#
# features.yaml assigns each feature a tier; the profile (stable/unstable/
# experimental) selects the tiers. The generator honours the same selection
# when deciding which detour namespaces to emit, so CMake has to honour it too.
# Globbing every feature .cpp regardless
# meant a disabled feature was still compiled while the symbols it references
# were deliberately not generated - which surfaces as a wall of
# "detour_X has not been declared" errors on a clean build, and only on a
# clean build, because an incremental one still has the old generated header.
# The old workaround was to rename the .cpp by hand when disabling a feature;
# that is no longer needed.
set(FEATURES_YAML "${CMAKE_CURRENT_SOURCE_DIR}/src/features/features.yaml")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FEATURES_YAML}")

execute_process(
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_hooks.py"
            --list-enabled --profile "${SOF_BUDDY_PROFILE}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE ENABLED_FEATURES_RAW
    RESULT_VARIABLE ENABLED_FEATURES_RESULT
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT ENABLED_FEATURES_RESULT EQUAL 0)
    message(FATAL_ERROR "Could not read enabled features from ${FEATURES_YAML}")
endif()
string(REPLACE "\n" ";" ENABLED_FEATURES "${ENABLED_FEATURES_RAW}")

set(FEATURE_SOURCES "")
set(FEATURE_DEFINES "")
foreach(feature IN LISTS ENABLED_FEATURES)
    string(STRIP "${feature}" feature)
    if(feature STREQUAL "")
        continue()
    endif()
    file(GLOB_RECURSE _feature_sources CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/features/${feature}/*.cpp"
    )
    list(APPEND FEATURE_SOURCES ${_feature_sources})
    # SOF_FEATURE_<NAME> lets the shim's detach path call only the teardown
    # entry points that were actually compiled (see src/gamex86.cpp).
    string(TOUPPER "${feature}" _feature_upper)
    list(APPEND FEATURE_DEFINES "SOF_FEATURE_${_feature_upper}")
endforeach()
message(STATUS "Enabled features: ${ENABLED_FEATURES}")

set(SHIM_SOURCES
    src/gamex86.cpp
    src/log.cpp
    src/detours.cpp
    src/buddy_import.cpp
    src/shared_hook_manager.cpp
    src/tick_gate.cpp
    third_party/DetourXS/ADE32.cpp
    third_party/DetourXS/detourxs.cpp
)

# Vendored wasm3 (MIT). Built only when mod_loader is part of the profile.
set(SOF_BUDDY_EXTRA_LIBS "")
if("mod_loader" IN_LIST ENABLED_FEATURES)
    set(WASM3_SOURCES
        third_party/wasm3/src/m3_bind.c
        third_party/wasm3/src/m3_code.c
        third_party/wasm3/src/m3_compile.c
        third_party/wasm3/src/m3_core.c
        third_party/wasm3/src/m3_emit.c
        third_party/wasm3/src/m3_env.c
        third_party/wasm3/src/m3_exec.c
        third_party/wasm3/src/m3_function.c
        third_party/wasm3/src/m3_info.c
        third_party/wasm3/src/m3_module.c
        third_party/wasm3/src/m3_parse.c
    )
    add_library(wasm3 STATIC ${WASM3_SOURCES})
    target_include_directories(wasm3 PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/wasm3/src"
    )
    target_compile_definitions(wasm3 PRIVATE d_m3MaxLinearMemoryPages=1024)
    target_compile_options(wasm3 PRIVATE -w)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        target_compile_options(wasm3 PRIVATE -ggdb3 -gdwarf-4)
    endif()
    list(APPEND SOF_BUDDY_EXTRA_LIBS wasm3)
endif()

add_library(gamex86 SHARED
    ${SHIM_SOURCES}
    ${FEATURE_SOURCES}
    ${GENERATED_SOURCES}
    cmake/gamex86.def
)
add_custom_target(sofplus_cmd_catalog DEPENDS ${GENERATED_DIR}/generated_cmd_catalog.h)
add_dependencies(gamex86 sofplus_cmd_catalog)

# Remove the 'lib' prefix so it builds as 'gamex86.dll' instead of 'libgamex86.dll'
set_target_properties(gamex86 PROPERTIES
    PREFIX ""
    OUTPUT_NAME "gamex86"
)

target_compile_definitions(gamex86 PRIVATE ${FEATURE_DEFINES})

target_include_directories(gamex86 PRIVATE
    include
    third_party
    ${GENERATED_DIR}
)

target_link_libraries(gamex86 PRIVATE
    ${SOF_BUDDY_EXTRA_LIBS}
    kernel32
    user32
    gdi32
    winspool
    shell32
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    winhttp
)

target_link_options(gamex86 PRIVATE
    -static-libgcc
    -static-libstdc++
    -static
    -Wl,--stack,0x800000
)

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    # -ggdb3: Maximum debug information including macro definitions
    # -gdwarf-4: Maximum compatibility with debugger and older toolchains
    target_compile_options(gamex86 PRIVATE -ggdb3 -gdwarf-4)
endif()
