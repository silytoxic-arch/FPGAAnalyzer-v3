cmake_minimum_required(VERSION 3.24)
project(FPGAAnalyzer VERSION 3.3.0 LANGUAGES CXX)
set(FPGA_ANALYZER_PRERELEASE_SUFFIX "-rc.1")
set(FPGA_ANALYZER_DISPLAY_VERSION "${PROJECT_VERSION}${FPGA_ANALYZER_PRERELEASE_SUFFIX}")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(FPGA_ANALYZER_BUILD_GUI "Build the Qt desktop application" ON)
option(FPGA_ENABLE_RUST "Build and link the Rust static analysis kernel (fpga_ffi)" ON)
option(FPGA_ENABLE_TEST_FFI_PANIC_INJECTION "Test-only Rust FFI panic injection (MUST remain OFF for formal Release builds)" OFF)
option(FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK "Test-only CLI cache-hit secondary-check integration hook (MUST remain OFF for formal Release builds)" OFF)
option(FPGA_BUILD_BENCHMARKS "Build optional M0 benchmark and spy test targets (excluded from release packages)" OFF)
include(CTest)
include(GNUInstallDirs)

add_library(fpga_build_options INTERFACE)
target_compile_definitions(fpga_build_options INTERFACE
    FPGA_ANALYZER_VERSION="${FPGA_ANALYZER_DISPLAY_VERSION}"
    $<$<BOOL:${FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK}>:FPGA_ENABLE_TEST_CACHE_SECONDARY_CHECK_HOOK=1>
    $<$<PLATFORM_ID:Windows>:NOMINMAX>
    $<$<CXX_COMPILER_ID:MSVC>:_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR>)
target_compile_options(fpga_build_options INTERFACE
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /utf-8>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>)
if(MSVC)
    target_link_options(fpga_build_options INTERFACE /STACK:8388608)
endif()

find_package(Threads REQUIRED)

add_library(fpga_core STATIC
    src/analysis/analysis_cache.cpp
    src/analysis/analyzer.cpp
    src/analysis/auto_fixer.cpp
    src/analysis/baseline.cpp
    src/analysis/completeness.cpp
    src/analysis/line_statistics.cpp
    src/analysis/software_metrics.cpp
    src/analysis/report_diff.cpp
    src/analysis/rule_catalog.cpp
    src/analysis/rule_localization.cpp
    src/analysis/ruleset_io.cpp
    src/analysis/rtl_ir.cpp
    src/analysis/standard_profiles.cpp
    src/analysis/standard_evaluator.cpp
    src/analysis/standard_verilog_clock_reset_rules.cpp
    src/analysis/standard_verilog_native_rules.cpp
    src/analysis/standard_vhdl_clock_rules.cpp
    src/analysis/standard_vhdl_naming_rules.cpp
    src/analysis/waiver_store.cpp
    src/analysis/yosys_backend.cpp
    src/core/application_info.cpp
    src/core/mini_json.cpp
    src/core/project.cpp
    src/core/safe_file_io.cpp
    src/database/design_database.cpp
    src/parser/design_parser.cpp
    src/parser/preprocessor.cpp
    src/parser/frontend_preprocessor.cpp
    src/parser/frontend_source_view.cpp
    src/parser/vendor/yosys_preproc.cpp
    src/parser/semantic_analyzer.cpp
    src/parser/timing_analyzer.cpp
    src/project/config_file.cpp
    src/project/constraints.cpp
    src/project/eda_project_importer.cpp
    src/project/file_list.cpp
    src/report/report_writer.cpp
    src/report/problem_descriptions.cpp)
target_include_directories(fpga_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(fpga_core PRIVATE fpga_build_options Threads::Threads)
if(NOT WIN32)
    find_package(Iconv REQUIRED)
    target_link_libraries(fpga_core PRIVATE Iconv::Iconv)
else()
    target_link_libraries(fpga_core PUBLIC advapi32)
endif()

if(FPGA_ENABLE_RUST)
    find_program(CARGO_EXECUTABLE cargo
        HINTS "$ENV{HOME}/.cargo/bin" "$ENV{USERPROFILE}/.cargo/bin"
        REQUIRED)
    set(FPGA_RUST_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/rust/Cargo.toml")
    set(FPGA_RUST_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/rust-target")
    if(WIN32)
        set(FPGA_RUST_LIB_NAME "fpga_ffi.lib")
    else()
        set(FPGA_RUST_LIB_NAME "libfpga_ffi.a")
    endif()
    set(FPGA_RUST_LIB_PATH "${FPGA_RUST_TARGET_DIR}/release/${FPGA_RUST_LIB_NAME}")
    file(GLOB_RECURSE FPGA_RUST_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rust/Cargo.toml"
        "${CMAKE_CURRENT_SOURCE_DIR}/rust/Cargo.lock"
        "${CMAKE_CURRENT_SOURCE_DIR}/rust/crates/*.toml"
        "${CMAKE_CURRENT_SOURCE_DIR}/rust/crates/*.rs")
    set(FPGA_RUST_EXTRA_FEATURES "")
    if(FPGA_ENABLE_TEST_FFI_PANIC_INJECTION)
        set(FPGA_RUST_EXTRA_FEATURES --features test-panic-injection)
    endif()
    add_custom_command(
        OUTPUT "${FPGA_RUST_LIB_PATH}"
        COMMAND "${CARGO_EXECUTABLE}" build --release --locked
                --manifest-path "${FPGA_RUST_MANIFEST}"
                --target-dir "${FPGA_RUST_TARGET_DIR}"
                --package fpga_ffi
                ${FPGA_RUST_EXTRA_FEATURES}
        DEPENDS ${FPGA_RUST_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/rust"
        COMMENT "Building Rust static analysis kernel (fpga_ffi --release)"
        VERBATIM)
    add_custom_target(fpga_rust_kernel_build DEPENDS "${FPGA_RUST_LIB_PATH}")
    add_library(fpga_rust_kernel STATIC IMPORTED GLOBAL)
    set_target_properties(fpga_rust_kernel PROPERTIES
        IMPORTED_LOCATION "${FPGA_RUST_LIB_PATH}")
    add_dependencies(fpga_rust_kernel fpga_rust_kernel_build)
    target_compile_definitions(fpga_core PUBLIC FPGA_HAS_RUST_KERNEL=1)
    target_link_libraries(fpga_core PUBLIC fpga_rust_kernel)
    if(WIN32)
        target_link_libraries(fpga_core PUBLIC ws2_32 userenv bcrypt ntdll advapi32 synchronization)
    endif()
    add_test(NAME rust_workspace_unit
        COMMAND "${CARGO_EXECUTABLE}" test --locked
                --manifest-path "${FPGA_RUST_MANIFEST}"
                --target-dir "${FPGA_RUST_TARGET_DIR}")
endif()

if(WIN32)
    # Needed by fpga_core (safe_file_io.cpp CNG SHA-256) under both Rust ON and Rust OFF builds.
    target_link_libraries(fpga_core PUBLIC bcrypt)
endif()

add_library(fpga_test_hooks_prod STATIC src/core/test_fault_hooks_prod.cpp)
target_include_directories(fpga_test_hooks_prod PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(fpga_test_hooks_prod PRIVATE fpga_build_options)

add_library(fpga_test_hooks_test STATIC src/core/test_fault_hooks_test.cpp)
target_include_directories(fpga_test_hooks_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(fpga_test_hooks_test PRIVATE fpga_build_options)

add_executable(fpga_analyzer_cli src/cli/main.cpp src/cli/command_line.cpp)
target_link_libraries(fpga_analyzer_cli PRIVATE fpga_core fpga_test_hooks_prod fpga_build_options
    $<$<PLATFORM_ID:Windows>:shell32>)
if(WIN32)
    target_sources(fpga_analyzer_cli PRIVATE
        assets/windows/fpga_analyzer_cli.rc
        assets/windows/fpga_analyzer.manifest)
endif()

if(FPGA_ANALYZER_BUILD_GUI)
    find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets Concurrent Svg)
    add_library(fpga_gui STATIC src/gui/main_window.cpp src/gui/main_window.h src/gui/studio_widgets.cpp src/gui/studio_widgets.h src/gui/v2_dialogs.cpp src/gui/v2_dialogs.h)
    target_link_libraries(fpga_gui PUBLIC fpga_core Qt6::Widgets Qt6::Concurrent Qt6::Svg PRIVATE fpga_build_options)
    qt_add_resources(FPGA_BRANDING_RESOURCES src/gui/branding.qrc)
    # One owning target for generated resource source. Sharing its filename
    # across root/tests directories loses the custom-command dependency in
    # fresh parallel Makefile builds; share compiled objects instead.
    add_library(fpga_branding OBJECT ${FPGA_BRANDING_RESOURCES})
    target_link_libraries(fpga_branding PRIVATE Qt6::Core)
    add_executable(fpga_analyzer WIN32 MACOSX_BUNDLE src/gui/main.cpp $<TARGET_OBJECTS:fpga_branding>)
    target_link_libraries(fpga_analyzer PRIVATE fpga_gui fpga_test_hooks_prod fpga_build_options)
    if(WIN32)
        target_sources(fpga_analyzer PRIVATE
            assets/windows/fpga_analyzer.rc
            assets/windows/fpga_analyzer.manifest)
    endif()
    set_target_properties(fpga_analyzer PROPERTIES
        MACOSX_BUNDLE_BUNDLE_NAME "FPGA HDL Static Analyzer"
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.fpgaanalyzer.desktop"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}.1"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${FPGA_ANALYZER_DISPLAY_VERSION}"
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "")
    if(APPLE)
        set(APP_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/branding/hdl-analyzer.icns")
        target_sources(fpga_analyzer PRIVATE "${APP_ICON}")
        set_source_files_properties("${APP_ICON}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
        set_property(TARGET fpga_analyzer PROPERTY MACOSX_BUNDLE_ICON_FILE hdl-analyzer.icns)
        find_program(MACDEPLOYQT_EXECUTABLE macdeployqt
            HINTS "${Qt6_DIR}/../../../bin"
            REQUIRED)
        find_program(QMAKE_EXECUTABLE qmake
            HINTS "${Qt6_DIR}/../../../bin"
            REQUIRED)
        find_program(INSTALL_NAME_TOOL_EXECUTABLE install_name_tool REQUIRED)
        find_program(CODESIGN_EXECUTABLE codesign REQUIRED)
        execute_process(
            COMMAND "${QMAKE_EXECUTABLE}" -query QT_INSTALL_PLUGINS
            OUTPUT_VARIABLE QT_INSTALL_PLUGINS
            OUTPUT_STRIP_TRAILING_WHITESPACE
            COMMAND_ERROR_IS_FATAL ANY)
        execute_process(
            COMMAND "${QMAKE_EXECUTABLE}" -query QT_INSTALL_TRANSLATIONS
            OUTPUT_VARIABLE QT_INSTALL_TRANSLATIONS
            OUTPUT_STRIP_TRAILING_WHITESPACE
            COMMAND_ERROR_IS_FATAL ANY)
        set_property(TARGET fpga_analyzer APPEND PROPERTY LINK_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/gui/qt.conf")
        add_custom_command(TARGET fpga_analyzer POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E remove_directory
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns"
            COMMAND "${CMAKE_COMMAND}" -E remove_directory
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/Frameworks"
            COMMAND "${MACDEPLOYQT_EXECUTABLE}"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>"
                    -always-overwrite
                    -no-plugins
                    -no-codesign
            COMMAND "${CMAKE_COMMAND}" -E make_directory
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns/platforms"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns/styles"
            COMMAND "${CMAKE_COMMAND}" -E copy
                    "${QT_INSTALL_PLUGINS}/platforms/libqcocoa.dylib"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns/platforms/libqcocoa.dylib"
            COMMAND "${CMAKE_COMMAND}" -E copy
                    "${QT_INSTALL_PLUGINS}/styles/libqmacstyle.dylib"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns/styles/libqmacstyle.dylib"
            COMMAND "${INSTALL_NAME_TOOL_EXECUTABLE}" -delete_rpath
                    "@loader_path/../../../../lib"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns/platforms/libqcocoa.dylib"
            COMMAND "${INSTALL_NAME_TOOL_EXECUTABLE}" -add_rpath
                    "@loader_path/../../Frameworks"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns/platforms/libqcocoa.dylib"
            COMMAND "${INSTALL_NAME_TOOL_EXECUTABLE}" -delete_rpath
                    "@loader_path/../../../../lib"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns/styles/libqmacstyle.dylib"
            COMMAND "${INSTALL_NAME_TOOL_EXECUTABLE}" -add_rpath
                    "@loader_path/../../Frameworks"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/PlugIns/styles/libqmacstyle.dylib"
            COMMAND "${CMAKE_COMMAND}" -E copy
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/gui/qt.conf"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/Resources/qt.conf"
            COMMAND "${CMAKE_COMMAND}" -E make_directory
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/Resources/translations"
            COMMAND "${CMAKE_COMMAND}" -E copy
                    "${QT_INSTALL_TRANSLATIONS}/qtbase_zh_CN.qm"
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>/Contents/Resources/translations/qtbase_zh_CN.qm"
            COMMAND "${CODESIGN_EXECUTABLE}" --force --deep --sign -
                    "$<TARGET_BUNDLE_DIR:fpga_analyzer>"
            COMMENT "Deploying Qt frameworks and plugins into fpga_analyzer.app"
            VERBATIM)
    endif()
endif()

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

install(TARGETS fpga_analyzer_cli
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
if(FPGA_ANALYZER_BUILD_GUI)
    install(TARGETS fpga_analyzer
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        BUNDLE DESTINATION ".")
    if(WIN32)
        find_program(WINDEPLOYQT_EXECUTABLE windeployqt
            HINTS "${Qt6_DIR}/../../../bin"
            REQUIRED)
        find_program(QMAKE_EXECUTABLE qmake
            HINTS "${Qt6_DIR}/../../../bin")
        set(QT_INSTALL_TRANSLATIONS "")
        if(QMAKE_EXECUTABLE)
            execute_process(
                COMMAND "${QMAKE_EXECUTABLE}" -query QT_INSTALL_TRANSLATIONS
                OUTPUT_VARIABLE QT_INSTALL_TRANSLATIONS
                OUTPUT_STRIP_TRAILING_WHITESPACE)
        endif()
        install(FILES assets/windows/qt.conf
            DESTINATION "${CMAKE_INSTALL_BINDIR}")
        set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION "${CMAKE_INSTALL_BINDIR}")
        set(CMAKE_INSTALL_UCRT_LIBRARIES TRUE)
        include(InstallRequiredSystemLibraries)
        install(CODE
            "execute_process(COMMAND \"${WINDEPLOYQT_EXECUTABLE}\" --release --no-opengl-sw --dir \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\" \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}/fpga_analyzer.exe\" COMMAND_ERROR_IS_FATAL ANY)")
        if(QT_INSTALL_TRANSLATIONS AND EXISTS "${QT_INSTALL_TRANSLATIONS}/qtbase_zh_CN.qm")
            install(FILES "${QT_INSTALL_TRANSLATIONS}/qtbase_zh_CN.qm"
                DESTINATION "${CMAKE_INSTALL_BINDIR}/translations")
        endif()
    endif()
endif()
install(FILES THIRD_PARTY_NOTICES.md DESTINATION ".")
install(FILES README.md
    DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(DIRECTORY docs/
    DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(DIRECTORY examples/
    DESTINATION "${CMAKE_INSTALL_DATADIR}/fpga-analyzer/examples")

set(CPACK_PACKAGE_NAME "FPGA-HDL-Static-Analyzer")
set(CPACK_PACKAGE_VENDOR "FPGA HDL Static Analyzer Project")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Static analysis, lint, RTL risk, and design-structure analysis for FPGA HDL")
set(CPACK_PACKAGE_VERSION "${FPGA_ANALYZER_DISPLAY_VERSION}")
set(CPACK_PACKAGE_FILE_NAME
    "${CPACK_PACKAGE_NAME}-${FPGA_ANALYZER_DISPLAY_VERSION}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")
set(CPACK_GENERATOR "ZIP")
include(CPack)
