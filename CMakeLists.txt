cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NilVersion.cmake")
set(NILCOMPILER_STANDALONE OFF)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(NILCOMPILER_STANDALONE ON)
    project(nilcompiler VERSION "${NIL_VERSION_NUMERIC}" LANGUAGES C CXX)
endif()

include(GNUInstallDirs)
find_package(Threads REQUIRED)

option(NIL_ENABLE_LLVM "Enable the optional LLVM native backend" ON)
option(NIL_PATTERN_NO_CACHE "Compile patterns per call without a thread-local program cache" OFF)
option(NIL_ENABLE_OPENSSL_TLS "Enable interpreter TLS on Linux using OpenSSL 3" OFF)
option(NIL_ENABLE_ICU_IDNA "Enable interpreter UTS #46 domain conversion using ICU" OFF)
option(NIL_ENABLE_DESKTOP_INHIBIT "Enable desktop session sleep inhibitor leases on Linux using GIO" OFF)
option(NIL_ENABLE_LIBSECRET_KEYRING "Enable interpreter desktop keyring on Linux using libsecret" OFF)
option(NIL_ENABLE_LIBYAML "Enable NILData YAML decoding using libyaml" OFF)
option(NIL_ENABLE_QR_PNG "Enable interpreter QR PNG encoding using static qrcodegen" OFF)
option(NIL_ENABLE_ZLIB "Enable bounded zlib streams in the interpreter when zlib is installed" ON)
set(
    NIL_NATIVE_LINKER_DRIVER
    "${CMAKE_CXX_COMPILER}"
    CACHE STRING
    "Compiler driver used to link NIL native executables on non-Windows hosts"
)

set(NILCOMPILER_CORE_SOURCES
    src/analysis.cpp
    src/default_analyzer.cpp
    src/lexer.cpp
    src/annotation_arguments.cpp
    src/authoring.cpp
    src/kernel_lowering.cpp
    src/parser.cpp
    src/pattern_syntax.cpp
    # Matrix front end: a second surface over the same AST, type checker and
    # NIL generator. See matrix/docs/front-end-plan.md.
    src/matrix_lexer.cpp
    src/matrix_parser.cpp
    src/matrix_diagnostics.cpp
    src/matrix_hag_bridge.cpp
    # Binary Hivemind source shares the Ny/Matrix checker and generator.
    src/hive_binary.cpp
    src/hive_codec.cpp
    src/matrix_submission.cpp
    src/submission_profile.cpp
    src/submission_request.cpp
    src/submission_session.cpp
    src/submission_session_compile.cpp
    src/submission_session_cli.cpp
    src/codegen.cpp
    src/vm.cpp
    src/live_program.cpp
    src/net_idna.cpp
    src/process_support.cpp
    src/keyring_support.cpp
    src/desktop_inhibit.cpp
    src/qr_png.cpp
    src/preprocessor.cpp
    src/type_checker.cpp
    src/trait_members.cpp
    src/trait_default.cpp
    src/proof_check.cpp
    src/ownership_check.cpp
    src/effect_check.cpp
    src/owned_contract.cpp
    src/concurrency_contract.cpp
    src/nil_loader.cpp
    src/class_contract.cpp
    src/diagnostics.cpp
    src/context_extractor.cpp
    src/executable_context.cpp
)

# One desktop provider per platform: GTK on Linux, Win32 on Windows, and
# AppKit on macOS. All implement the same ui.v1 contract and
# share its toolkit-independent half through src/ui_runtime_shared.hpp, so
# exactly one of them is ever compiled into the runtime.
if(WIN32)
    set(NIL_UI_PROVIDER_SOURCE src/ui_runtime_win32.cpp)
    set(NIL_GAME_PLATFORM_SOURCE src/game_platform_win32.cpp)
elseif(APPLE)
    enable_language(OBJCXX)
    set(NIL_UI_PROVIDER_SOURCE src/ui_runtime_appkit.mm)
    set(NIL_GAME_PLATFORM_SOURCE src/game_platform_none.cpp)
    # ARC owns the toolkit objects the provider stores in its node table.
    set_source_files_properties(src/ui_runtime_appkit.mm PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc")
else()
    set(NIL_UI_PROVIDER_SOURCE src/ui_runtime.cpp)
    set(NIL_GAME_PLATFORM_SOURCE src/game_platform_linux.cpp)
endif()

# Compile the runtime once as PIC so both the portable SDK shared library and
# the static companion use the same implementation and versioned C ABI.
add_library(nilruntime_objects OBJECT
    src/native_runtime.cpp
    src/memory_profile.cpp
    src/owned_runtime.cpp
    src/secure_file_io.cpp
    src/secure_workspace_mutation.cpp
    src/secure_workspace_remove.cpp
    src/rooted_file_stage.cpp
    src/rooted_text_search.cpp
    src/database_runtime.cpp
    src/webview_runtime.cpp
    src/display_runtime.cpp
    ${NIL_UI_PROVIDER_SOURCE}
    src/game_runtime.cpp
    src/game_vorbis.cpp
    ${NIL_GAME_PLATFORM_SOURCE}
    src/pattern_engine.cpp
    src/nildata.cpp
)
target_compile_features(nilruntime_objects PUBLIC cxx_std_17)
if(NIL_PATTERN_NO_CACHE)
    set_property(SOURCE src/pattern_engine.cpp APPEND PROPERTY COMPILE_DEFINITIONS NIL_PATTERN_NO_CACHE=1)
endif()
target_link_libraries(nilruntime_objects PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
set_target_properties(nilruntime_objects PROPERTIES
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(nilruntime_objects PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

add_library(nilruntime STATIC $<TARGET_OBJECTS:nilruntime_objects>)
add_library(nilruntime_shared SHARED $<TARGET_OBJECTS:nilruntime_objects>)
foreach(nil_runtime_target IN ITEMS nilruntime nilruntime_shared)
    target_compile_features(${nil_runtime_target} PUBLIC cxx_std_17)
    target_link_libraries(${nil_runtime_target} PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
    if(WIN32)
        # PostgreSQL's bounded socket wait and numeric-address validation use
        # Winsock; propagate it to static build-tree consumers as well as DLLs.
        # The Win32 desktop provider calls USER32 and GDI32 directly, unlike
        # the dynamically loaded GTK provider, so those travel the same way.
        target_link_libraries(${nil_runtime_target} PUBLIC ws2_32 user32 gdi32 advapi32)
    endif()
    if(APPLE)
        # The AppKit desktop provider calls Cocoa and CoreGraphics directly,
        # so both travel to every consumer of the runtime.
        target_link_libraries(${nil_runtime_target} PUBLIC "-framework Cocoa" "-framework CoreGraphics")
    endif()
    set_target_properties(${nil_runtime_target} PROPERTIES
        CXX_EXTENSIONS OFF
        OUTPUT_NAME nil
    )
endforeach()

if(NIL_ENABLE_LIBYAML)
    find_path(NIL_LIBYAML_INCLUDE_DIR NAMES yaml.h REQUIRED)
    find_library(NIL_LIBYAML_LIBRARY NAMES yaml REQUIRED)
    target_compile_definitions(nilruntime_objects PRIVATE NIL_ENABLE_LIBYAML=1)
    target_sources(nilruntime_objects PRIVATE src/nildata_yaml.cpp)
    target_include_directories(nilruntime_objects PRIVATE "${NIL_LIBYAML_INCLUDE_DIR}")
    foreach(nil_runtime_target IN ITEMS nilruntime nilruntime_shared)
        target_link_libraries(${nil_runtime_target} PUBLIC "${NIL_LIBYAML_LIBRARY}")
    endforeach()
endif()
# Keep nil.lib available for static linking on Windows. The DLL import library
# needs a distinct name because both runtime forms share the library directory.
set_target_properties(nilruntime_shared PROPERTIES
    ARCHIVE_OUTPUT_NAME nil_import
    WINDOWS_EXPORT_ALL_SYMBOLS ON
)

add_library(nilcompiler_core STATIC ${NILCOMPILER_CORE_SOURCES})
nil_apply_version(nilcompiler_core)

target_compile_features(nilcompiler_core PUBLIC cxx_std_17)
set_target_properties(nilcompiler_core PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(nilcompiler_core PUBLIC nilruntime)

if(NIL_ENABLE_QR_PNG)
    find_path(NIL_QRCODEGEN_INCLUDE_DIR NAMES qrcodegen.h PATH_SUFFIXES qrcodegen REQUIRED)
    find_library(NIL_QRCODEGEN_STATIC_LIBRARY NAMES libqrcodegen.a REQUIRED)
    if(NOT NIL_QRCODEGEN_STATIC_LIBRARY MATCHES "[.]a$")
        message(FATAL_ERROR "QR PNG encoding requires the static qrcodegen library")
    endif()
    target_include_directories(nilcompiler_core PRIVATE "${NIL_QRCODEGEN_INCLUDE_DIR}")
    target_compile_definitions(nilcompiler_core PRIVATE NIL_ENABLE_QR_PNG)
    target_link_libraries(nilcompiler_core PRIVATE "${NIL_QRCODEGEN_STATIC_LIBRARY}")
endif()

if(NIL_ENABLE_ZLIB)
    find_package(ZLIB QUIET)
    if(ZLIB_FOUND)
        target_compile_definitions(nilcompiler_core PRIVATE NIL_ENABLE_ZLIB)
        target_link_libraries(nilcompiler_core PRIVATE ZLIB::ZLIB)
    endif()
endif()

if(NIL_ENABLE_OPENSSL_TLS)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "NIL_ENABLE_OPENSSL_TLS is currently supported on Linux")
    endif()
    find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL)
    target_sources(nilcompiler_core PRIVATE src/net_tls.cpp)
    target_compile_definitions(nilcompiler_core PRIVATE NIL_ENABLE_OPENSSL_TLS)
    target_link_libraries(nilcompiler_core PRIVATE OpenSSL::SSL)
endif()

if(NIL_ENABLE_ICU_IDNA)
    find_package(ICU 60 REQUIRED COMPONENTS uc)
    set_property(SOURCE src/net_idna.cpp APPEND PROPERTY COMPILE_DEFINITIONS NIL_ENABLE_ICU_IDNA)
    target_link_libraries(nilcompiler_core PRIVATE ICU::uc)
endif()

if(NIL_ENABLE_DESKTOP_INHIBIT)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "NIL_ENABLE_DESKTOP_INHIBIT is currently supported on Linux")
    endif()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NIL_DESKTOP_GIO REQUIRED IMPORTED_TARGET gio-2.0>=2.44)
    target_compile_definitions(nilcompiler_core PRIVATE NIL_ENABLE_DESKTOP_INHIBIT)
    target_link_libraries(nilcompiler_core PRIVATE PkgConfig::NIL_DESKTOP_GIO)
endif()

if(NIL_ENABLE_LIBSECRET_KEYRING)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "NIL_ENABLE_LIBSECRET_KEYRING is currently supported on Linux")
    endif()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NIL_LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1>=0.20)
    target_compile_definitions(nilcompiler_core PRIVATE NIL_ENABLE_LIBSECRET_KEYRING)
    target_link_libraries(nilcompiler_core PRIVATE PkgConfig::NIL_LIBSECRET)
endif()

# Only the compiler discharges properties. No generated program needs a
# solver. ON makes a missing dependency an error for release/CI builds.
set(NIL_ENABLE_PROOFS AUTO CACHE STRING "Compile-time property checker (AUTO, ON or OFF)")
set_property(CACHE NIL_ENABLE_PROOFS PROPERTY STRINGS AUTO ON OFF)
if(NOT NIL_ENABLE_PROOFS MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "NIL_ENABLE_PROOFS must be AUTO, ON or OFF")
endif()
if(NOT NIL_ENABLE_PROOFS STREQUAL "OFF")
    find_path(NIL_Z3_INCLUDE_DIR z3++.h)
    find_library(NIL_Z3_LIBRARY NAMES z3 libz3)
    if(NIL_Z3_INCLUDE_DIR AND NIL_Z3_LIBRARY)
        target_compile_definitions(nilcompiler_core PRIVATE NIL_HAS_Z3=1)
        target_include_directories(nilcompiler_core SYSTEM PRIVATE "${NIL_Z3_INCLUDE_DIR}")
        target_link_libraries(nilcompiler_core PRIVATE "${NIL_Z3_LIBRARY}")
        set_property(TARGET nilcompiler_core PROPERTY NIL_HAS_PROOFS TRUE)
        message(STATUS "Compile-time property checker enabled with ${NIL_Z3_LIBRARY}")
    elseif(NIL_ENABLE_PROOFS STREQUAL "ON")
        message(FATAL_ERROR "NIL_ENABLE_PROOFS=ON requires the Z3 C++ headers and library")
    endif()
endif()

# These headers are currently internal build headers. Keep the source directory
# available to build-tree consumers without advertising a deleted install tree.
target_include_directories(nilcompiler_core
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>"
)

if(MSVC)
    target_compile_options(nilcompiler_core PRIVATE /permissive)
    target_compile_definitions(nilcompiler_core PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

if(NIL_ENABLE_LLVM)
    find_package(LLVM CONFIG QUIET)
    if(LLVM_FOUND)
        message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
        message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")

        if(WIN32)
            include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NilLlvmDia.cmake")
            nil_relocate_llvm_dia()
        endif()

        target_sources(nilcompiler_core PRIVATE src/llvm_backend.cpp)
        target_include_directories(nilcompiler_core SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})

        # LLVM_DEFINITIONS contains command-line-style -D flags. Apply them to
        # llvm_backend.cpp alone - the only source that includes LLVM headers -
        # rather than to the whole core, let alone sibling projects.
        #
        # This is not just tidiness. On Windows LLVM_DEFINITIONS carries
        # -DUNICODE -D_UNICODE, and the Windows SDK declares the ANSI entry
        # point as the unsuffixed GetEnvironmentStrings, defining
        # GetEnvironmentStringsA as an alias only when UNICODE is NOT set.
        # Applying these flags core-wide therefore broke vm.cpp's environment
        # lookup purely as a side effect of enabling the LLVM backend.
        if(LLVM_DEFINITIONS)
            separate_arguments(
                NILCOMPILER_LLVM_DEFINITIONS
                NATIVE_COMMAND
                "${LLVM_DEFINITIONS}"
            )
            set_source_files_properties(
                src/llvm_backend.cpp
                PROPERTIES COMPILE_OPTIONS "${NILCOMPILER_LLVM_DEFINITIONS}"
            )
        endif()

        if("AArch64" IN_LIST LLVM_TARGETS_TO_BUILD)
            set(NIL_LLVM_CROSS_COMPONENTS AArch64)
            target_compile_definitions(nilcompiler_core PRIVATE NIL_LLVM_AARCH64=1)
        endif()
        llvm_map_components_to_libnames(
            NILCOMPILER_LLVM_LIBRARIES
            Core
            Support
            Object
            native
            ${NIL_LLVM_CROSS_COMPONENTS}
            OrcJIT
            ExecutionEngine
        )
        target_link_libraries(
            nilcompiler_core
            PUBLIC ${NILCOMPILER_LLVM_LIBRARIES}
        )
        target_compile_definitions(nilcompiler_core PUBLIC NY_HAS_LLVM=1)
    else()
        message(STATUS "LLVM not found - native codegen disabled")
    endif()
else()
    message(STATUS "LLVM native codegen disabled (NIL_ENABLE_LLVM=OFF)")
endif()

# The supported db2 boundary dynamically loads providers, so an installed static
# runtime does not embed build-machine library paths in native executables.
find_path(NILCOMPILER_SQLITE_INCLUDE_DIR sqlite3.h)
if(NILCOMPILER_SQLITE_INCLUDE_DIR)
    target_include_directories(nilruntime_objects PRIVATE "${NILCOMPILER_SQLITE_INCLUDE_DIR}")
    target_compile_definitions(nilruntime_objects PRIVATE NIL_DB_SQLITE=1)
endif()

# PostgreSQL headers enable the dynamically loaded db2 provider on each host.
# The old experimental VM-only db.* dispatcher is no longer compiled.
find_path(NILCOMPILER_POSTGRESQL_INCLUDE_DIR libpq-fe.h
    PATHS
        "C:/Program Files/PostgreSQL/18/include"
        "C:/Program Files/PostgreSQL/17/include"
        "C:/Program Files/PostgreSQL/16/include"
        /usr/include/postgresql
        /usr/local/include/postgresql
        /usr/include
)
if(NILCOMPILER_POSTGRESQL_INCLUDE_DIR)
    target_include_directories(nilruntime_objects PRIVATE "${NILCOMPILER_POSTGRESQL_INCLUDE_DIR}")
    target_compile_definitions(nilruntime_objects PRIVATE NIL_DB_POSTGRESQL=1)
endif()

add_executable(nilcompiler src/main.cpp)
if(MSVC)
    # The Web Matrix fixtures overflow the default Windows thread reserve
    # during compilation. Reserve address space only for the compiler.
    target_link_options(nilcompiler PRIVATE "/STACK:8388608")
endif()
if(APPLE)
    target_sources(nilcompiler PRIVATE src/compiler_module_fingerprint_darwin.cpp)
    set_source_files_properties(src/compiler_module_fingerprint_darwin.cpp PROPERTIES
        COMPILE_OPTIONS "-fblocks")
endif()
if(WIN32)
    target_sources(nilcompiler PRIVATE ../nillinker/process_runner.cpp)
    target_link_libraries(nilcompiler PRIVATE advapi32)
endif()
nil_apply_version(nilcompiler)
target_link_libraries(nilcompiler PRIVATE nilcompiler_core)
target_compile_features(nilcompiler PRIVATE cxx_std_17)
set_target_properties(nilcompiler PROPERTIES CXX_EXTENSIONS OFF)
if(BUILD_TESTING)
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    add_test(NAME nil.library-assertion-paths
        COMMAND "${Python3_EXECUTABLE}" -I -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/library_assertion_paths.py"
            --compiler $<TARGET_FILE:nilcompiler>)
    set_tests_properties(nil.library-assertion-paths PROPERTIES LABELS "tools;sdk;rc" TIMEOUT 60)
    # The full framework supplies the sibling execution tools and nilstd.
    if(CMAKE_PROJECT_NAME STREQUAL "NILFramework" AND NOT CMAKE_CROSSCOMPILING)
        set(capture_fixture "${CMAKE_CURRENT_BINARY_DIR}/vm-capture.exe")
        add_test(NAME nil.vm-capture.build
            COMMAND $<TARGET_FILE:nilcompiler> -q --bundle
                --interpreter $<TARGET_FILE:nilinterpreter>
                --sdk-path "${CMAKE_CURRENT_SOURCE_DIR}/../nilstd/src"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/vm_capture.ny"
                -o "${capture_fixture}")
        set_tests_properties(nil.vm-capture.build PROPERTIES
            FIXTURES_SETUP vm_capture LABELS "runtime;vm" TIMEOUT 60)
        add_test(NAME nil.vm-capture.run COMMAND "${capture_fixture}")
        set_tests_properties(nil.vm-capture.run PROPERTIES
            FIXTURES_REQUIRED vm_capture LABELS "runtime;vm" TIMEOUT 45)
    endif()
    if(CMAKE_PROJECT_NAME STREQUAL "NILFramework" AND NIL_ENABLE_LLVM AND
       LLVM_FOUND AND NOT CMAKE_CROSSCOMPILING)
        add_test(NAME nil.native-monotonic-clock
            COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_monotonic_clock.py"
                --compiler $<TARGET_FILE:nilcompiler>
                --interpreter $<TARGET_FILE:nilinterpreter>
                --assembler $<TARGET_FILE:nilassembler>
                --linker $<TARGET_FILE:nillinker>
                --runtime $<TARGET_FILE:nilruntime>
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/../nilstd/src")
        set_tests_properties(nil.native-monotonic-clock PROPERTIES
            LABELS "native;runtime;stdlib" TIMEOUT 120)
    endif()
    if(NOT NILCOMPILER_STANDALONE)
        add_test(NAME nil.scratchpad
            COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/scratchpad.py"
                --compiler $<TARGET_FILE:nilcompiler>
                --interpreter $<TARGET_FILE:nilinterpreter>
                --llvm "${NIL_ENABLE_LLVM}")
        set_tests_properties(nil.scratchpad PROPERTIES LABELS "ny;matrix;routes" TIMEOUT 180)
        set(authoring_tools --compiler $<TARGET_FILE:nilcompiler>
            --interpreter $<TARGET_FILE:nilinterpreter>)
        foreach(feature IN ITEMS local_closures authoring)
            string(REPLACE "_" "-" test_name "${feature}")
            add_test(NAME nil.${test_name}
                COMMAND "${Python3_EXECUTABLE}" -I -B
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/${feature}.py"
                    ${authoring_tools} --llvm "${NIL_ENABLE_LLVM}"
                    --hive-root "${CMAKE_CURRENT_SOURCE_DIR}/../hive")
            set_tests_properties(nil.${test_name} PROPERTIES LABELS "ny;matrix;hive;routes" TIMEOUT 180)
        endforeach()
        add_test(NAME nil.kernels
            COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/kernels.py"
                ${authoring_tools} --llvm "${NIL_ENABLE_LLVM}"
                --hive-root "${CMAKE_CURRENT_SOURCE_DIR}/../hive"
                --nilstd "${CMAKE_CURRENT_SOURCE_DIR}/../nilstd/src")
        set_tests_properties(nil.kernels PROPERTIES LABELS "ny;matrix;hive;routes" TIMEOUT 420)
        set(record_operator_mode)
        if(NIL_ENABLE_LLVM)
            set(record_operator_mode --native)
        endif()
        add_test(NAME nil.record-operators
            COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/record_operators.py"
                ${authoring_tools} --nilstd "${CMAKE_CURRENT_SOURCE_DIR}/../nilstd/src"
                ${record_operator_mode})
        set_tests_properties(nil.record-operators PROPERTIES LABELS "ny;matrix;hive;routes" TIMEOUT 180)
        add_test(NAME matrix.expression-joins
            COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/expression_joins.py"
                --compiler $<TARGET_FILE:nilcompiler>
                --interpreter $<TARGET_FILE:nilinterpreter>
                --nilstd "${CMAKE_CURRENT_SOURCE_DIR}/../nilstd/src")
        set_tests_properties(matrix.expression-joins PROPERTIES LABELS "matrix;routes;rc" TIMEOUT 180)
    endif()
    add_executable(nil_pattern_preflight_tests tests/pattern_preflight.cpp)
    target_link_libraries(nil_pattern_preflight_tests PRIVATE nilruntime)
    target_include_directories(nil_pattern_preflight_tests PRIVATE src)
    add_test(NAME nil.pattern-engine-preflight COMMAND nil_pattern_preflight_tests)
    set_tests_properties(nil.pattern-engine-preflight PROPERTIES LABELS "runtime;patterns")
    # Exercise the same contracts as nil.pattern-engine in an ordinary hosted build.
    if(NOT NIL_PATTERN_NO_CACHE)
        add_executable(nil_uncached_pattern_tests
            "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pattern_engine_tests.cpp" src/pattern_engine.cpp)
        target_compile_features(nil_uncached_pattern_tests PRIVATE cxx_std_17)
        target_include_directories(nil_uncached_pattern_tests PRIVATE src)
        target_compile_definitions(nil_uncached_pattern_tests PRIVATE NIL_PATTERN_NO_CACHE=1)
        add_test(NAME nil.pattern-engine-uncached COMMAND nil_uncached_pattern_tests)
        set_tests_properties(nil.pattern-engine-uncached PROPERTIES LABELS "runtime;patterns")
    endif()
    add_executable(ny_preprocessor_identity_tests
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/preprocessor_identity_tests.cpp")
    target_link_libraries(ny_preprocessor_identity_tests PRIVATE nilcompiler_core)
    nil_apply_version(ny_preprocessor_identity_tests)
    add_test(NAME ny.preprocessor-identity COMMAND ny_preprocessor_identity_tests)
    set_tests_properties(ny.preprocessor-identity PROPERTIES LABELS "tools;release;rc" TIMEOUT 30)
    add_executable(ny_preprocessor_conditional_tests
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/preprocessor_conditional_tests.cpp")
    target_link_libraries(ny_preprocessor_conditional_tests PRIVATE nilcompiler_core)
    add_test(NAME ny.preprocessor-conditionals COMMAND ny_preprocessor_conditional_tests)
    set_tests_properties(ny.preprocessor-conditionals PROPERTIES LABELS "tools;parser" TIMEOUT 30)
    add_executable(nil_annotation_arguments_tests
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/annotation_arguments_tests.cpp")
    target_link_libraries(nil_annotation_arguments_tests PRIVATE nilcompiler_core)
    add_test(NAME nil.annotation-arguments COMMAND nil_annotation_arguments_tests)
    set_tests_properties(nil.annotation-arguments PROPERTIES LABELS "tools;parser" TIMEOUT 30)
endif()
target_compile_definitions(
    nilcompiler
    PRIVATE
        NIL_NATIVE_LINKER_DRIVER="${NIL_NATIVE_LINKER_DRIVER}"
        NY_NATIVE_INSTALL_LIBDIR="${CMAKE_INSTALL_LIBDIR}"
)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NilNativeYamlLink.cmake")
nil_configure_native_yaml_link(nilcompiler)

if(MSVC)
    target_compile_options(nilcompiler PRIVATE /permissive)
    target_compile_definitions(nilcompiler PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# nilcompiler_core is an implementation detail shared by the in-tree tools.
# The static libnil companion is linked automatically into native programs.
# libnil.so (or the host shared-library equivalent) exposes the same C ABI for
# embedders. SDK staging places both beside the tools before package-sdk.py
# seals them under nillib/native; conventional installs use normal host paths.
install(TARGETS nilcompiler RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
if(CMAKE_INSTALL_BINDIR STREQUAL ".")
    install(TARGETS nilruntime ARCHIVE DESTINATION ".")
    install(TARGETS nilruntime_shared
        # The sealed SDK ships the static archive and shared runtime only.
        # Conventional Windows installs below retain the DLL import library.
        ARCHIVE DESTINATION "." EXCLUDE_FROM_ALL
        LIBRARY DESTINATION "."
        RUNTIME DESTINATION "."
    )
else()
    install(TARGETS nilruntime nilruntime_shared
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )
endif()
