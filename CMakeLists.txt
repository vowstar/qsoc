# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2023-2025 Huang Rui <vowstar@gmail.com>

cmake_minimum_required(VERSION 3.28)

include(GNUInstallDirs)

# Add CMAKE_MODULE_PATH to find custom modules
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Options
option(ENABLE_CLANG_TIDY   "Enable static analysis with clang-tidy"       OFF)
option(ENABLE_UNIT_TEST    "Enable unit test"                              ON)
option(ENABLE_DOXYGEN      "Enable documentation generation with Doxygen" OFF)
option(ENABLE_SPDX_HEADERS "Enable adding SPDX headers to source files"   OFF)
option(ENABLE_TEST_CLEANUP "Automatically cleanup test files after test"  OFF)
option(QSOC_PREFER_SYSTEM_LIBS "Prefer system libraries over bundled submodules" OFF)
# CMake Settings
set(CMAKE_INCLUDE_CURRENT_DIR ON)

set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile commands for tools like cppcheck and clangd
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Project settings
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/common/config.h" CONFIG_H_CONTENT)
string(REGEX MATCH "#define QSOC_VERSION \"([0-9]+\\.[0-9]+\\.[0-9]+)\"" _ ${CONFIG_H_CONTENT})
set(QSOC_VERSION ${CMAKE_MATCH_1})
message(STATUS "Project version: qsoc ${QSOC_VERSION}")

project(qsoc VERSION ${QSOC_VERSION} LANGUAGES CXX)

# QT
find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS
    Core
    Gui
    LinguistTools
    Network
    PrintSupport
    Qml
    Svg
    Test
    Widgets
)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS
    Core
    Gui
    LinguistTools
    Network
    PrintSupport
    Qml
    Svg
    Test
    Widgets
)

if (Qt6_FOUND)
    find_package(Qt6 COMPONENTS Core5Compat REQUIRED)
    set(QT_LIBRARIES Qt6::Core5Compat)
endif()

# Package config (optional, Windows may not have it)
find_package(PkgConfig)
include(CheckCXXSymbolExists)
include(CMakePushCheckState)

# Slang(sv-lang)
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(SVLANG IMPORTED_TARGET sv-lang>=12.1.0)
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND SVLANG_FOUND)
    message(STATUS "Use system sv-lang library: ${SVLANG_LIBRARIES} ${SVLANG_VERSION}")
    set(SVLANG_LIBRARIES PkgConfig::SVLANG)
else()
    set(FETCHCONTENT_SOURCE_DIR_FMT "${CMAKE_CURRENT_SOURCE_DIR}/external/fmt"
        CACHE PATH "Bundled fmt sources")
    set(FETCHCONTENT_SOURCE_DIR_BOOST_REGEX "${CMAKE_CURRENT_SOURCE_DIR}/external/boost-regex"
        CACHE PATH "Bundled Boost.Regex sources")
    set(FETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS "${CMAKE_CURRENT_SOURCE_DIR}/external/tomlplusplus"
        CACHE PATH "Bundled tomlplusplus sources")
    add_subdirectory(external/slang)
    if(TARGET mimalloc-obj)
        # The allocator object copy requires one translation unit.
        set_target_properties(mimalloc-obj PROPERTIES
            AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    endif()
    set(SVLANG_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/slang/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/external/slang/external"
    )
    set(SVLANG_LIBRARIES slang::slang)
    message(STATUS "Use local sv-lang library: ${SVLANG_LIBRARIES}")
endif()

# JSON
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(JSON IMPORTED_TARGET nlohmann_json>=3.11.0)
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND JSON_FOUND)
    message(STATUS "Use system nlohmann_json library: ${JSON_LIBRARIES} ${JSON_VERSION}")
    set(JSON_LIBRARIES PkgConfig::JSON)
else()
    add_subdirectory(external/json)
    set(JSON_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/json/single_include"
    )
    set(JSON_LIBRARIES nlohmann_json::nlohmann_json)
    message(STATUS "Use local nlohmann_json library: ${JSON_LIBRARIES} ${JSON_INCLUDE_DIRS}")
endif()

# INJA
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(INJA IMPORTED_TARGET inja>=3.0.0)
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND INJA_FOUND)
    message(STATUS "Use system inja library: ${INJA_LIBRARIES} ${INJA_VERSION}")
    set(INJA_LIBRARIES PkgConfig::INJA)
else()
    set(INJA_USE_EMBEDDED_JSON OFF)
    set(INJA_INSTALL OFF)
    set(INJA_INSTALL_SINGLE_HEADER OFF)
    set(INJA_EXPORT OFF)
    set(INJA_BUILD_TESTS OFF)
    add_subdirectory(external/inja)
    set(INJA_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/inja/include"
    )
    set(INJA_LIBRARIES inja)
    message(STATUS "Use local inja library: ${INJA_LIBRARIES} ${INJA_INCLUDE_DIRS}")
endif()

# YAML
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(YAML IMPORTED_TARGET yaml-cpp>=0.7.0)
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND YAML_FOUND)
    message(STATUS "Use system yaml-cpp library: ${YAML_LIBRARIES} ${YAML_VERSION}")
    set(YAML_LIBRARIES PkgConfig::YAML)
else()
    set(YAML_CPP_BUILD_TESTS   OFF CACHE BOOL "disable yaml tests")
    set(YAML_CPP_BUILD_TOOLS   OFF CACHE BOOL "disable yaml tools")
    set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "disable yaml contrib")
    add_subdirectory(external/yaml)
    set(YAML_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/yaml/include"
    )
    set(YAML_LIBRARIES yaml-cpp)
    message(STATUS "Use local yaml-cpp library: ${YAML_LIBRARIES} ${YAML_INCLUDE_DIRS}")
endif()

# CSV
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(CSV IMPORTED_TARGET rapidcsv>=8.80)
    if(NOT CSV_FOUND)
        find_path(CSV_INCLUDE_DIR NAMES rapidcsv.h)
        if(CSV_INCLUDE_DIR)
            set(CSV_FOUND TRUE)
            set(CSV_INCLUDE_DIRS "${CSV_INCLUDE_DIR}")
            set(CSV_LIBRARIES "")
            set(CSV_VERSION "system header")
        endif()
    endif()
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND CSV_FOUND)
    message(STATUS "Use system rapidcsv library: ${CSV_LIBRARIES} ${CSV_VERSION}")
    if(TARGET PkgConfig::CSV)
        set(CSV_LIBRARIES PkgConfig::CSV)
    endif()
else()
    add_subdirectory(external/csv)
    set(CSV_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/csv/src"
    )
    set(CSV_LIBRARIES rapidcsv)
    message(STATUS "Use local rapidcsv library: ${CSV_LIBRARIES} ${CSV_INCLUDE_DIRS}")
endif()

# GPDS
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(GPDS IMPORTED_TARGET gpds>=1.5.1)
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND GPDS_FOUND)
    message(STATUS "Use system gpds library: ${GPDS_LIBRARIES} ${GPDS_VERSION}")
    set(GPDS_LIBRARIES PkgConfig::GPDS)
    set(QSOC_USE_SYSTEM_GPDS ON)
else()
    set(GPDS_BUILD_TESTS OFF CACHE BOOL "disable gpds tests")
    set(GPDS_BUILD_EXAMPLES OFF CACHE BOOL "disable gpds examples build")
    set(GPDS_BUILD_STATIC ON CACHE BOOL "Build static library.")
    set(GPDS_BUILD_SHARED OFF CACHE BOOL "Build shared library.")
    add_subdirectory(external/gpds)
    set(GPDS_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/gpds/gpds"
    )
    set(GPDS_LIBRARIES gpds::gpds-static)
    set(QSOC_USE_SYSTEM_GPDS OFF)
    message(STATUS "Use local gpds library: ${GPDS_LIBRARIES} ${GPDS_INCLUDE_DIRS}")
endif()

# QSCHEMATIC
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(QSCHEMATIC IMPORTED_TARGET qschematic>=3.1.0)
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND QSCHEMATIC_FOUND)
    message(STATUS "Use system qschematic library: ${QSCHEMATIC_LIBRARIES} ${QSCHEMATIC_VERSION}")
    set(QSCHEMATIC_LIBRARIES PkgConfig::QSCHEMATIC)
else()
    set(QSCHEMATIC_BUILD_DEMO               OFF CACHE BOOL "disable qschematic demo build")
    set(QSCHEMATIC_DEPENDENCY_GPDS_DOWNLOAD OFF CACHE BOOL "disable qschematic gpds sources download")
    set(QSCHEMATIC_DEPENDENCY_GPDS_TARGET   "gpds::gpds-static" CACHE STRING "The CMake target of the GPDS library to use")
    if(QSOC_USE_SYSTEM_GPDS)
        set(QSOC_GPDS_LINK_TARGET "PkgConfig::GPDS")
        set(QSOC_GPDS_CONFIG_INCLUDE "${GPDS_INCLUDE_DIRS}")
    else()
        set(QSOC_GPDS_LINK_TARGET "gpds-static")
        set(QSOC_GPDS_CONFIG_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/external/gpds")
    endif()
    # Generate gpds-config.cmake to provide gpds::gpds-static target
    set(gpds_DIR "${CMAKE_CURRENT_BINARY_DIR}/external/gpds/gpds")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/external/gpds/gpds")

    # Create gpds-config.cmake with proper target definitions
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/external/gpds/gpds/gpds-config.cmake" "
# GPDS Configuration File
set(PACKAGE_VERSION \"1.10.0\")
set(GPDS_VERSION \"1.10.0\")

# Define the gpds::gpds-static target if it doesn't exist
if(NOT TARGET gpds::gpds-static)
    add_library(gpds::gpds-static INTERFACE IMPORTED)
    set_target_properties(gpds::gpds-static PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES \"${QSOC_GPDS_CONFIG_INCLUDE}\"
        INTERFACE_LINK_LIBRARIES \"${QSOC_GPDS_LINK_TARGET}\"
    )
endif()

# Set variables for compatibility
set(GPDS_FOUND TRUE)
set(GPDS_INCLUDE_DIRS \"${QSOC_GPDS_CONFIG_INCLUDE}\")
set(GPDS_LIBRARIES gpds::gpds-static)
")

    # Create gpds-config-version.cmake for version checking
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/external/gpds/gpds/gpds-config-version.cmake" "
# GPDS Version Configuration File
set(PACKAGE_VERSION \"1.10.0\")

# Version compatibility check
if(\"1.10.0\" VERSION_LESS \"\${PACKAGE_FIND_VERSION}\")
    set(PACKAGE_VERSION_COMPATIBLE FALSE)
else()
    set(PACKAGE_VERSION_COMPATIBLE TRUE)
    if(\"\${PACKAGE_FIND_VERSION}\" STREQUAL \"1.10.0\")
        set(PACKAGE_VERSION_EXACT TRUE)
    endif()
endif()
")
    add_subdirectory(external/qschematic)
    set(QSCHEMATIC_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/qschematic/qschematic"
    )
    set(QSCHEMATIC_LIBRARIES qschematic-static)
    message(STATUS "Use local qschematic library: ${QSCHEMATIC_LIBRARIES} ${QSCHEMATIC_INCLUDE_DIRS}")
endif()

# BIGINT
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(BIGINT IMPORTED_TARGET bigint>=2010.04.30)
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND BIGINT_FOUND)
    message(STATUS "Use system bigint library: ${BIGINT_LIBRARIES} ${BIGINT_VERSION}")
    set(BIGINT_LIBRARIES PkgConfig::BIGINT)
else()
    add_subdirectory(external/bigint)
    set(BIGINT_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/bigint"
    )
    set(BIGINT_LIBRARIES bigint::bigint)
    message(STATUS "Use local bigint library: ${BIGINT_LIBRARIES} ${BIGINT_INCLUDE_DIRS}")
endif()

# ANTLR4
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(ANTLR4 IMPORTED_TARGET antlr4-runtime>=4.13.0)
    if(NOT ANTLR4_FOUND)
        find_package(antlr4-runtime 4.13 QUIET)
        if(antlr4-runtime_FOUND)
            if(TARGET antlr4_shared)
                set(ANTLR4_FOUND TRUE)
                set(ANTLR4_INCLUDE_DIRS "${ANTLR4_INCLUDE_DIR}")
                set(ANTLR4_LIBRARIES antlr4_shared)
                set(ANTLR4_VERSION "${ANTLR_VERSION}")
            elseif(TARGET antlr4_static)
                set(ANTLR4_FOUND TRUE)
                set(ANTLR4_INCLUDE_DIRS "${ANTLR4_INCLUDE_DIR}")
                set(ANTLR4_LIBRARIES antlr4_static)
                set(ANTLR4_VERSION "${ANTLR_VERSION}")
            endif()
        endif()
    endif()
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND ANTLR4_FOUND)
    message(STATUS "Use system antlr4-runtime library: ${ANTLR4_LIBRARIES} ${ANTLR4_VERSION}")
    if(TARGET PkgConfig::ANTLR4)
        set(ANTLR4_LIBRARIES PkgConfig::ANTLR4)
    endif()
else()
    # Configure ANTLR4 C++ runtime build options
    set(ANTLR4_BUILD_CPP_TESTS OFF CACHE BOOL "disable antlr4 cpp tests")
    set(ANTLR4_INSTALL OFF CACHE BOOL "disable antlr4 install")
    set(WITH_DEMO OFF CACHE BOOL "disable antlr4 demo")
    set(WITH_LIBCXX OFF CACHE BOOL "disable antlr4 libcxx")
    set(ANTLR_BUILD_CPP_TESTS OFF CACHE BOOL "disable antlr4 build cpp tests")
    # antlr4 defaults to the static CRT (/MT); qsoc links Qt's /MD
    set(WITH_STATIC_CRT OFF CACHE BOOL "link antlr4 against the shared CRT" FORCE)
    add_subdirectory(external/antlr4/runtime/Cpp)
    set(ANTLR4_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/antlr4/runtime/Cpp/runtime/src"
    )
    set(ANTLR4_LIBRARIES antlr4_static)
    message(STATUS "Use local antlr4-runtime library: ${ANTLR4_LIBRARIES} ${ANTLR4_INCLUDE_DIRS}")
endif()

# SYSTEMRDL
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(SYSTEMRDL IMPORTED_TARGET systemrdl>=0.1.0)
endif()
if (QSOC_PREFER_SYSTEM_LIBS AND SYSTEMRDL_FOUND)
    message(STATUS "Use system systemrdl library: ${SYSTEMRDL_LIBRARIES} ${SYSTEMRDL_VERSION}")
    set(SYSTEMRDL_LIBRARIES PkgConfig::SYSTEMRDL)
else()
    # Configure SystemRDL to use local dependencies and disable unnecessary components
    set(USE_SYSTEM_NLOHMANN_JSON ON CACHE BOOL "enable systemrdl to use local json as system")
    set(USE_SYSTEM_INJA ON CACHE BOOL "enable systemrdl to use local inja as system")
    set(USE_SYSTEM_ANTLR4 ON CACHE BOOL "enable systemrdl to use local antlr4 as system")
    set(SYSTEMRDL_BUILD_TOOLS OFF CACHE BOOL "disable systemrdl tools")
    set(SYSTEMRDL_BUILD_TESTS OFF CACHE BOOL "disable systemrdl tests")
    set(SYSTEMRDL_BUILD_SHARED OFF CACHE BOOL "disable systemrdl shared library")
    set(SYSTEMRDL_BUILD_STATIC ON CACHE BOOL "enable systemrdl static library")
    # Set up variables for SystemRDL to treat our local libraries as "system" libraries
    if(JSON_INCLUDE_DIRS)
        set(NLOHMANN_JSON_INCLUDE_DIR "${JSON_INCLUDE_DIRS}" CACHE PATH "systemrdl nlohmann_json include dir" FORCE)
        set(NLOHMANN_JSON_INCLUDE_DIRS "${JSON_INCLUDE_DIRS}" CACHE PATH "systemrdl nlohmann_json include dirs" FORCE)
        set(NLOHMANN_JSON_FOUND TRUE CACHE BOOL "systemrdl nlohmann_json found" FORCE)
    endif()
    if(INJA_INCLUDE_DIRS)
        set(INJA_INCLUDE_DIR "${INJA_INCLUDE_DIRS}" CACHE PATH "systemrdl inja include dir" FORCE)
        set(INJA_INCLUDE_DIRS "${INJA_INCLUDE_DIRS}" CACHE PATH "systemrdl inja include dirs" FORCE)
        set(INJA_FOUND TRUE CACHE BOOL "systemrdl inja found" FORCE)
    endif()
    # Set ANTLR4 variables to bypass pkg-config and manual search
    set(ANTLR4_INCLUDE_DIR "${ANTLR4_INCLUDE_DIRS}" CACHE PATH "systemrdl antlr4 include dir" FORCE)
    set(ANTLR4_INCLUDE_DIRS "${ANTLR4_INCLUDE_DIRS}" CACHE PATH "systemrdl antlr4 include dirs" FORCE)
    set(ANTLR4_LIBRARY "${ANTLR4_LIBRARIES}" CACHE STRING "systemrdl antlr4 library" FORCE)
    set(ANTLR4_LIBRARIES "${ANTLR4_LIBRARIES}" CACHE STRING "systemrdl antlr4 libraries" FORCE)
    set(ANTLR4_FOUND TRUE CACHE BOOL "systemrdl antlr4 found" FORCE)
    # Also set the variables that pkg_check_modules would set
    set(ANTLR4_CFLAGS "" CACHE STRING "systemrdl antlr4 cflags")
    set(ANTLR4_CFLAGS_OTHER "" CACHE STRING "systemrdl antlr4 cflags other")
    set(ANTLR4_LDFLAGS "" CACHE STRING "systemrdl antlr4 ldflags")
    set(ANTLR4_LDFLAGS_OTHER "" CACHE STRING "systemrdl antlr4 ldflags other")
    add_subdirectory(external/systemrdl)
    set(SYSTEMRDL_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/systemrdl/include/systemrdl"
    )
    set(SYSTEMRDL_LIBRARIES SystemRDL::systemrdl_static)
    message(STATUS "Use local systemrdl library: ${SYSTEMRDL_LIBRARIES} ${SYSTEMRDL_INCLUDE_DIRS}")
endif()

# FMT
# Check if fmt target already exists (to avoid conflicts with FetchContent or other mechanisms)
if(NOT TARGET fmt::fmt)
    if(QSOC_PREFER_SYSTEM_LIBS)
        pkg_check_modules(FMT IMPORTED_TARGET fmt>=10.0.0)
    endif()
    if (QSOC_PREFER_SYSTEM_LIBS AND FMT_FOUND)
        message(STATUS "Use system fmt library: ${FMT_LIBRARIES} ${FMT_VERSION}")
        set(FMT_LIBRARIES PkgConfig::FMT)
    else()
        set(FMT_INSTALL OFF CACHE BOOL "disable fmt install")
        set(FMT_TEST OFF CACHE BOOL "disable fmt tests")
        add_subdirectory(external/fmt)
        set(FMT_INCLUDE_DIRS
            "${CMAKE_CURRENT_SOURCE_DIR}/external/fmt/include"
        )
        set(FMT_LIBRARIES fmt::fmt)
        message(STATUS "Use local fmt library: ${FMT_LIBRARIES} ${FMT_INCLUDE_DIRS}")
    endif()
else()
    # fmt target already exists, just set the variables
    set(FMT_LIBRARIES fmt::fmt)
    get_target_property(FMT_INCLUDE_DIRS fmt::fmt INTERFACE_INCLUDE_DIRECTORIES)
    if(NOT FMT_INCLUDE_DIRS)
        set(FMT_INCLUDE_DIRS "")
    endif()
    message(STATUS "Use existing fmt target: ${FMT_LIBRARIES}")
endif()

# Keep bundled third-party builds static and out of CTest even when system OpenSSL or libssh2 is used.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "static third-party libs" FORCE)
set(BUILD_TESTING     OFF CACHE BOOL "no third-party tests"    FORCE)

# LIBSSH2 (prefer system libssh2 only if it provides libssh2_channel_has_exit_status)
set(QSOC_USE_BUNDLED_LIBSSH2 ON)
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(LIBSSH2 IMPORTED_TARGET libssh2>=1.11.0)
    if(LIBSSH2_FOUND)
        cmake_push_check_state(RESET)
        set(CMAKE_REQUIRED_INCLUDES ${LIBSSH2_INCLUDE_DIRS})
        set(CMAKE_REQUIRED_LIBRARIES PkgConfig::LIBSSH2)
        check_cxx_symbol_exists(libssh2_channel_has_exit_status "libssh2.h" QSOC_SYSTEM_LIBSSH2_HAS_EXIT_STATUS)
        cmake_pop_check_state()
        if(QSOC_SYSTEM_LIBSSH2_HAS_EXIT_STATUS)
            message(STATUS "Use system libssh2 library: ${LIBSSH2_LIBRARIES} ${LIBSSH2_VERSION}")
            set(LIBSSH2_LIBRARIES PkgConfig::LIBSSH2)
            set(QSOC_USE_BUNDLED_LIBSSH2 OFF)
        else()
            message(STATUS "System libssh2 ${LIBSSH2_VERSION} lacks libssh2_channel_has_exit_status; using bundled libssh2")
        endif()
    endif()
endif()
if(QSOC_USE_BUNDLED_LIBSSH2)
    set(QSOC_HAVE_SYSTEM_OPENSSL OFF)
    # Prefer a system OpenSSL when libssh2 must be built from the bundled sources.
    if(QSOC_PREFER_SYSTEM_LIBS)
        find_package(OpenSSL QUIET)
        if(OpenSSL_FOUND)
            set(QSOC_HAVE_SYSTEM_OPENSSL ON)
            message(STATUS "Use system OpenSSL library: ${OPENSSL_VERSION}")
        endif()
    endif()
    if(NOT QSOC_HAVE_SYSTEM_OPENSSL)
        # AWS-LC (bundled, always static, libcrypto for the libssh2 OpenSSL backend)
        # Assembly needs NASM on MSVC and a single target on macOS; use C otherwise.
        if(MSVC OR CMAKE_OSX_ARCHITECTURES MATCHES ";")
            set(OPENSSL_NO_ASM ON)
        endif()
        set(BUILD_LIBSSL               OFF CACHE BOOL "aws-lc no libssl"         FORCE)
        set(BUILD_TOOL                 OFF CACHE BOOL "aws-lc no bssl tool"      FORCE)
        set(DISABLE_GO                 ON  CACHE BOOL "aws-lc pregenerated src"  FORCE)
        set(DISABLE_PERL               ON  CACHE BOOL "aws-lc pregenerated asm"  FORCE)
        set(ENABLE_SOURCE_MODIFICATION OFF CACHE BOOL "aws-lc read-only source"  FORCE)
        # aws-lc builds with -Werror; a new compiler or fortify level must not fail it.
        get_directory_property(QSOC_COMPILE_OPTIONS COMPILE_OPTIONS)
        if(NOT MSVC)
            add_compile_options(-Wno-error)
        endif()
        # EXCLUDE_FROM_ALL also keeps it out of the install set: its headers and
        # pkg-config files would shadow a system OpenSSL in the same prefix.
        add_subdirectory(external/aws-lc EXCLUDE_FROM_ALL)
        set_directory_properties(PROPERTIES COMPILE_OPTIONS "${QSOC_COMPILE_OPTIONS}")
        set_target_properties(crypto PROPERTIES SYSTEM ON)
        # libssh2 exports its build tree, which needs crypto in a build-tree export.
        export(TARGETS crypto NAMESPACE AWS:: FILE "${CMAKE_CURRENT_BINARY_DIR}/aws-lc-targets.cmake")
        message(STATUS "Use local aws-lc library: crypto")
    endif()

    # LIBSSH2 (bundled fallback, static; OpenSSL backend may be system or AWS-LC)
    set(CRYPTO_BACKEND           "OpenSSL" CACHE STRING "libssh2 crypto backend"  FORCE)
    # Preset: its try_compile cannot link a target that is not built yet.
    set(HAVE_BORINGSSL           OFF       CACHE BOOL   "aws-lc is not boringssl" FORCE)
    set(QSOC_MODULE_PATH "${CMAKE_MODULE_PATH}")
    if(NOT QSOC_HAVE_SYSTEM_OPENSSL)
        list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake/openssl")
    endif()
    set(BUILD_STATIC_LIBS        ON        CACHE BOOL   "libssh2 static"          FORCE)
    set(BUILD_EXAMPLES           OFF       CACHE BOOL   "libssh2 no examples"     FORCE)
    set(LIBSSH2_BUILD_DOCS       OFF       CACHE BOOL   "libssh2 no docs"         FORCE)
    set(LIBSSH2_USE_PKGCONFIG    OFF       CACHE BOOL   "libssh2 no pkg-config"   FORCE)
    set(ENABLE_ZLIB_COMPRESSION  OFF       CACHE BOOL   "libssh2 no zlib"         FORCE)
    add_subdirectory(external/libssh2 EXCLUDE_FROM_ALL)
    include(cmake/libssh2/ownership.cmake)
    set(CMAKE_MODULE_PATH "${QSOC_MODULE_PATH}")
    target_compile_definitions(libssh2_static PRIVATE
        LIBSSH2_3DES_ENABLE
        LIBSSH2_HMAC_RIPEMD_ENABLE
        LIBSSH2_HMAC_SHA1_ENABLE
        LIBSSH2_KEX_SHA1_ENABLE
        LIBSSH2_MD5_ENABLE
        LIBSSH2_MD5_PEM_ENABLE
        LIBSSH2_RSA_SHA1_ENABLE
    )
    set(LIBSSH2_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/libssh2/include"
    )
    set(LIBSSH2_LIBRARIES libssh2::libssh2_static)
    message(STATUS "Use local libssh2 library: ${LIBSSH2_LIBRARIES} ${LIBSSH2_INCLUDE_DIRS}")
endif()

# CMARK-GFM (prefer system cmark-gfm with core extensions; bundled static build is a fallback)
set(QSOC_USE_BUNDLED_CMARK_GFM ON)
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(CMARK_GFM IMPORTED_TARGET libcmark-gfm>=0.29.0)
    if(CMARK_GFM_FOUND)
        set(QSOC_SYSTEM_CMARK_LIBS PkgConfig::CMARK_GFM)
        cmake_push_check_state(RESET)
        set(CMAKE_REQUIRED_INCLUDES ${CMARK_GFM_INCLUDE_DIRS})
        set(CMAKE_REQUIRED_LIBRARIES ${QSOC_SYSTEM_CMARK_LIBS})
        check_cxx_symbol_exists(cmark_gfm_core_extensions_ensure_registered "cmark-gfm-core-extensions.h" QSOC_SYSTEM_CMARK_HAS_EXT)
        if(NOT QSOC_SYSTEM_CMARK_HAS_EXT)
            find_library(CMARK_GFM_EXTENSIONS_LIBRARY NAMES cmark-gfm-extensions)
            if(CMARK_GFM_EXTENSIONS_LIBRARY)
                list(APPEND QSOC_SYSTEM_CMARK_LIBS "${CMARK_GFM_EXTENSIONS_LIBRARY}")
                set(CMAKE_REQUIRED_LIBRARIES ${QSOC_SYSTEM_CMARK_LIBS})
                check_cxx_symbol_exists(cmark_gfm_core_extensions_ensure_registered "cmark-gfm-core-extensions.h" QSOC_SYSTEM_CMARK_HAS_EXT_LIB)
                if(QSOC_SYSTEM_CMARK_HAS_EXT_LIB)
                    set(QSOC_SYSTEM_CMARK_HAS_EXT TRUE)
                endif()
            endif()
        endif()
        cmake_pop_check_state()
        if(QSOC_SYSTEM_CMARK_HAS_EXT)
            message(STATUS "Use system cmark-gfm library: ${CMARK_GFM_LIBRARIES} ${CMARK_GFM_VERSION}")
            set(CMARK_GFM_LIBRARIES ${QSOC_SYSTEM_CMARK_LIBS})
            set(QSOC_USE_BUNDLED_CMARK_GFM OFF)
        else()
            message(STATUS "System cmark-gfm ${CMARK_GFM_VERSION} lacks core extensions; using bundled cmark-gfm")
        endif()
    endif()
endif()
if(QSOC_USE_BUNDLED_CMARK_GFM)
    # Upstream pins cmake_minimum_required(VERSION 3.6); CMake 4.x rejects
    # anything below 3.10 unless we override the minimum policy version.
    set(CMAKE_POLICY_VERSION_MINIMUM 3.10 CACHE STRING "cmark-gfm policy floor" FORCE)
    set(CMARK_TESTS          OFF CACHE BOOL "disable cmark-gfm tests"      FORCE)
    set(CMARK_SHARED         OFF CACHE BOOL "cmark-gfm no shared"          FORCE)
    set(CMARK_STATIC         ON  CACHE BOOL "cmark-gfm static"             FORCE)
    set(CMARK_LIB_FUZZER     OFF CACHE BOOL "no libFuzzer harness"         FORCE)
    set(CMARK_FUZZ_QUADRATIC OFF CACHE BOOL "no quadratic fuzz harness"    FORCE)
    add_subdirectory(external/cmark-gfm EXCLUDE_FROM_ALL)
    # Upstream unconditionally adds an executable + install() rules; keep
    # them out of qsoc's default build / install set.
    set_target_properties(cmark-gfm PROPERTIES EXCLUDE_FROM_ALL ON)
    set(CMARK_GFM_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/cmark-gfm/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/external/cmark-gfm/extensions"
        "${CMAKE_CURRENT_BINARY_DIR}/external/cmark-gfm/src"
        "${CMAKE_CURRENT_BINARY_DIR}/external/cmark-gfm/extensions"
    )
    set(CMARK_GFM_LIBRARIES
        libcmark-gfm-extensions_static
        libcmark-gfm_static
    )
    message(STATUS "Use local cmark-gfm library: ${CMARK_GFM_LIBRARIES}")
endif()

# LEXBOR (prefer system lexbor; bundled static build is a fallback)
set(QSOC_USE_BUNDLED_LEXBOR ON)
if(QSOC_PREFER_SYSTEM_LIBS)
    pkg_check_modules(LEXBOR IMPORTED_TARGET lexbor>=2.0)
    if(NOT LEXBOR_FOUND)
        find_path(LEXBOR_INCLUDE_DIR NAMES lexbor/lexbor.h lexbor/dom/dom.h)
        find_library(LEXBOR_LIBRARY NAMES lexbor)
        if(LEXBOR_INCLUDE_DIR AND LEXBOR_LIBRARY)
            set(LEXBOR_FOUND TRUE)
            set(LEXBOR_INCLUDE_DIRS "${LEXBOR_INCLUDE_DIR}")
            set(LEXBOR_LIBRARIES "${LEXBOR_LIBRARY}")
            set(LEXBOR_VERSION "system")
        endif()
    endif()
    if(LEXBOR_FOUND)
        message(STATUS "Use system lexbor library: ${LEXBOR_LIBRARIES} ${LEXBOR_VERSION}")
        if(TARGET PkgConfig::LEXBOR)
            set(LEXBOR_LIBRARIES PkgConfig::LEXBOR)
        endif()
        set(QSOC_USE_BUNDLED_LEXBOR OFF)
    endif()
endif()
if(QSOC_USE_BUNDLED_LEXBOR)
    set(LEXBOR_BUILD_SHARED   OFF CACHE BOOL "lexbor no shared"            FORCE)
    set(LEXBOR_BUILD_STATIC   ON  CACHE BOOL "lexbor static"               FORCE)
    set(LEXBOR_BUILD_EXAMPLES OFF CACHE BOOL "lexbor no examples"          FORCE)
    set(LEXBOR_BUILD_TESTS    OFF CACHE BOOL "lexbor no tests"             FORCE)
    set(LEXBOR_BUILD_UTILS    OFF CACHE BOOL "lexbor no utils"             FORCE)
    set(LEXBOR_INSTALL_HEADERS OFF CACHE BOOL "lexbor no header install"   FORCE)
    add_subdirectory(external/lexbor EXCLUDE_FROM_ALL)
    set(LEXBOR_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/external/lexbor/source"
    )
    set(LEXBOR_LIBRARIES lexbor_static)
    message(STATUS "Use local lexbor library: ${LEXBOR_LIBRARIES}")
endif()

add_subdirectory(cmake/prcm EXCLUDE_FROM_ALL)

enable_language(C)
option(QSOC_USE_BUNDLED_ZLIB "Use the bundled zlib" OFF)
if(QSOC_PREFER_SYSTEM_LIBS AND NOT QSOC_USE_BUNDLED_ZLIB)
    find_package(ZLIB 1.4 QUIET)
endif()
if(QSOC_PREFER_SYSTEM_LIBS AND ZLIB_FOUND AND NOT QSOC_USE_BUNDLED_ZLIB)
    set(QSOC_ZLIB_TARGET ZLIB::ZLIB)
    message(STATUS "Use system zlib library: ${ZLIB_LIBRARIES} ${ZLIB_VERSION_STRING}")
else()
    set(ZLIB_BUILD_SHARED OFF CACHE BOOL "zlib no shared" FORCE)
    set(ZLIB_BUILD_STATIC ON CACHE BOOL "zlib static" FORCE)
    set(ZLIB_BUILD_TESTING OFF CACHE BOOL "zlib no tests" FORCE)
    set(ZLIB_INSTALL OFF CACHE BOOL "zlib no install" FORCE)
    add_subdirectory(external/zlib EXCLUDE_FROM_ALL)
    set(QSOC_ZLIB_TARGET ZLIB::ZLIBSTATIC)
    message(STATUS "Use local zlib library: ${QSOC_ZLIB_TARGET}")
endif()
add_library(qsoc_fst STATIC
    external/libfst/fstapi.c
    external/libfst/fastlz.c
    external/libfst/lz4.c
)
target_include_directories(qsoc_fst PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/external/libfst")
target_link_libraries(qsoc_fst PUBLIC ${QSOC_ZLIB_TARGET})
if(NOT WIN32)
    target_compile_definitions(qsoc_fst PRIVATE _FILE_OFFSET_BITS=64 _POSIX_C_SOURCE=200809L)
    if(APPLE)
        target_compile_definitions(qsoc_fst PRIVATE _DARWIN_C_SOURCE)
    endif()
    target_link_libraries(qsoc_fst PUBLIC m)
endif()

file(GLOB_RECURSE PROJECT_CPP_FILES RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "src/*.cpp")
file(GLOB_RECURSE PROJECT_H_FILES   RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "src/*.h")
file(GLOB_RECURSE PROJECT_QRC_FILES RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "resource/*.qrc")
file(GLOB_RECURSE PROJECT_DOC_QRC_FILES RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "doc/*.qrc")
file(GLOB_RECURSE PROJECT_UI_FILES  RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "ui/*.ui")
file(GLOB_RECURSE PROJECT_TS_FILES  RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "i18n/*.ts")
file(GLOB_RECURSE APPONLY_TS_FILES  RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "i18n/app_*.ts")

# Small OS helpers are shared by clients and the business libraries.
set(QSOC_PLATFORM_FILES ${PROJECT_CPP_FILES} ${PROJECT_H_FILES})
list(FILTER QSOC_PLATFORM_FILES INCLUDE REGEX
    "src/common/qsoc(localendpoint|localpeer|processlimits|processowner|resourceusage(_p)?|sibling)\\..*")
add_library(qsoc_platform STATIC ${QSOC_PLATFORM_FILES})
target_include_directories(qsoc_platform PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(qsoc_platform PUBLIC Qt${QT_VERSION_MAJOR}::Core Qt${QT_VERSION_MAJOR}::Network)
if(WIN32)
    target_compile_definitions(qsoc_platform PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(qsoc_platform PUBLIC advapi32)
endif()

add_library(qsoc_smt STATIC
    src/smt/qsocsmtservice.cpp
    src/smt/qsocsmtservice.h
    src/smt/qsocsmtbroker.cpp
    src/smt/qsocsmtbroker.h
)
target_link_libraries(qsoc_smt PUBLIC qsoc_platform)
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(qsoc_smt PUBLIC -fexperimental-library)
endif()

add_library(qsoc_waveform STATIC
    src/agent/waveform/qsocfstclient.cpp
    src/agent/waveform/qsocfstclient.h
)
target_link_libraries(qsoc_waveform PUBLIC qsoc_platform)

set(QSOC_PROTOCOL_FILES ${PROJECT_CPP_FILES} ${PROJECT_H_FILES})
list(FILTER QSOC_PROTOCOL_FILES INCLUDE REGEX "src/agent/protocol/.*")
add_library(qsoc_agent_protocol STATIC ${QSOC_PROTOCOL_FILES})
target_include_directories(qsoc_agent_protocol PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_include_directories(qsoc_agent_protocol SYSTEM PUBLIC "${JSON_INCLUDE_DIRS}")
target_link_libraries(qsoc_agent_protocol PUBLIC Qt${QT_VERSION_MAJOR}::Core ${JSON_LIBRARIES})

set(QSOC_CLIENT_FILES ${PROJECT_CPP_FILES} ${PROJECT_H_FILES})
list(FILTER QSOC_CLIENT_FILES INCLUDE REGEX "src/agent/client/.*")
add_library(qsoc_agent_client STATIC ${QSOC_CLIENT_FILES})
target_link_libraries(qsoc_agent_client PUBLIC qsoc_agent_protocol qsoc_platform)

# Shared business code and the agent runtime have separate dependency graphs.
set(QSOC_COMMON_CPP "${PROJECT_CPP_FILES}")
list(FILTER QSOC_COMMON_CPP INCLUDE REGEX "src/common/.*")
set(QSOC_COMMON_HEADERS "${PROJECT_H_FILES}")
list(FILTER QSOC_COMMON_HEADERS INCLUDE REGEX "src/common/.*")
list(REMOVE_ITEM QSOC_COMMON_CPP ${QSOC_PLATFORM_FILES})
list(REMOVE_ITEM QSOC_COMMON_HEADERS ${QSOC_PLATFORM_FILES})
add_library(qsoc_common STATIC ${QSOC_COMMON_CPP} ${QSOC_COMMON_HEADERS})

set(QSOC_AGENT_CPP "${PROJECT_CPP_FILES}")
list(FILTER QSOC_AGENT_CPP INCLUDE REGEX "src/agent/.*")
list(FILTER QSOC_AGENT_CPP EXCLUDE REGEX "src/agent/(daemon|protocol|client|waveform)/.*")
set(QSOC_AGENT_HEADERS "${PROJECT_H_FILES}")
list(FILTER QSOC_AGENT_HEADERS INCLUDE REGEX "src/agent/.*")
list(FILTER QSOC_AGENT_HEADERS EXCLUDE REGEX "src/agent/(daemon|protocol|client|waveform)/.*")

include(GenerateExportHeader)
if(${QT_VERSION_MAJOR} GREATER_EQUAL 6)
    qt_add_library(qsoc_agent STATIC ${QSOC_AGENT_CPP} ${QSOC_AGENT_HEADERS})
else()
    add_library(qsoc_agent STATIC ${QSOC_AGENT_CPP} ${QSOC_AGENT_HEADERS})
endif()
generate_export_header(qsoc_agent
    BASE_NAME QSOC_AGENT
    EXPORT_MACRO_NAME QSOC_AGENT_API
    EXPORT_FILE_NAME qsocagent_export.h
    STATIC_DEFINE QSOC_AGENT_STATIC_DEFINE
)
target_include_directories(qsoc_common PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}"
)

target_include_directories(qsoc_common SYSTEM PUBLIC
    "${SVLANG_INCLUDE_DIRS}"
    "${JSON_INCLUDE_DIRS}"
    "${INJA_INCLUDE_DIRS}"
    "${YAML_INCLUDE_DIRS}"
    "${CSV_INCLUDE_DIRS}"
    "${GPDS_INCLUDE_DIRS}"
    "${BIGINT_INCLUDE_DIRS}"
    "${ANTLR4_INCLUDE_DIRS}"
    "${SYSTEMRDL_INCLUDE_DIRS}"
    "${FMT_INCLUDE_DIRS}"
)

set(QSOC_COMMON_LINK_LIBRARIES
    Qt${QT_VERSION_MAJOR}::Core
    Qt${QT_VERSION_MAJOR}::Network
    Qt${QT_VERSION_MAJOR}::Gui
    ${SVLANG_LIBRARIES}
    ${JSON_LIBRARIES}
    ${INJA_LIBRARIES}
    ${YAML_LIBRARIES}
    ${CSV_LIBRARIES}
    ${GPDS_LIBRARIES}
    ${BIGINT_LIBRARIES}
    ${ANTLR4_LIBRARIES}
    ${SYSTEMRDL_LIBRARIES}
    ${FMT_LIBRARIES}
)
target_link_libraries(qsoc_common PUBLIC qsoc_platform ${QSOC_COMMON_LINK_LIBRARIES})
target_link_libraries(qsoc_common PRIVATE libz3)
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(qsoc_common PUBLIC -fexperimental-library)
endif()
if(WIN32)
    target_link_libraries(qsoc_common PUBLIC ws2_32 advapi32)
    target_compile_definitions(qsoc_common PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()


target_link_libraries(qsoc_agent PUBLIC qsoc_common qsoc_agent_protocol qsoc_agent_client qsoc_smt qsoc_waveform)
target_include_directories(qsoc_agent SYSTEM PUBLIC "${LIBSSH2_INCLUDE_DIRS}" "${LEXBOR_INCLUDE_DIRS}")
target_link_libraries(qsoc_agent PUBLIC ${LIBSSH2_LIBRARIES} ${LEXBOR_LIBRARIES})
if(QSOC_USE_BUNDLED_LEXBOR)
    target_compile_definitions(qsoc_agent PUBLIC LEXBOR_STATIC)
endif()
# A system libcrypto or libssh2 that Qt loads must never bind to these copies.
if(UNIX AND NOT APPLE AND QSOC_USE_BUNDLED_LIBSSH2)
    target_link_options(qsoc_agent INTERFACE "LINKER:--exclude-libs,libcrypto.a:libssh2.a")
endif()
target_compile_definitions(qsoc_agent PUBLIC QSOC_AGENT_STATIC_DEFINE)

# The daemon: one process hosting agent sessions behind a unix socket.
qt_add_executable(qsoc-agentd
    MANUAL_FINALIZATION
    src/agent/daemon/main.cpp
    src/agent/daemon/qsocagentdaemon.cpp
    src/agent/daemon/qsocagentdaemon.h
    src/agent/daemon/qsocdaemonresources.cpp
    src/agent/daemon/qsocdaemonresources.h
)
target_include_directories(qsoc-agentd PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}"
)
target_link_libraries(qsoc-agentd PRIVATE qsoc_agent)
# Agent tools read the manual, the tokenizer table and the licenses from qrc.
qt_add_resources(QSOC_AGENTD_RESOURCES ${PROJECT_QRC_FILES} ${PROJECT_DOC_QRC_FILES})
target_sources(qsoc-agentd PRIVATE ${QSOC_AGENTD_RESOURCES})
install(TARGETS qsoc-agentd RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

add_executable(qsoc-smt-worker
    src/smtworker.cpp
    src/smt/qsocsmtengine.cpp
    src/smt/qsocsmtinput.cpp
    src/smt/qsocsmtworker.cpp
)
target_link_libraries(qsoc-smt-worker PRIVATE qsoc_smt libz3)
install(TARGETS qsoc-smt-worker RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

add_executable(qsoc-wave-worker
    src/waveworker.cpp
    src/agent/waveform/qsocfstworker.cpp
    src/agent/waveform/qsocfstworker.h
    src/agent/waveform/qsocfstwrapper.cpp
    src/agent/waveform/qsocfstwrapper.h
)
target_link_libraries(qsoc-wave-worker PRIVATE qsoc_platform qsoc_fst)
install(TARGETS qsoc-wave-worker RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

set(CMAKE_AUTOUIC_SEARCH_PATHS
    "${CMAKE_CURRENT_LIST_DIR}/ui"
    "${CMAKE_CURRENT_LIST_DIR}/i18n"
    "${CMAKE_CURRENT_LIST_DIR}/resource"
)

# Frontend libraries: qsoc_tui (terminal widgets and renderers), qsoc_cli
# (commands and the agent client) and qsoc_gui (windows and schematic).
# qsoc_core bundles all of them for the tests.
set(PROJECT_FRONTEND_FILES ${PROJECT_CPP_FILES} ${PROJECT_H_FILES})
set(QSOC_TUI_FILES ${PROJECT_FRONTEND_FILES})
list(FILTER QSOC_TUI_FILES INCLUDE REGEX
    "src/tui/.*")
set(QSOC_CLI_FILES ${PROJECT_FRONTEND_FILES})
list(FILTER QSOC_CLI_FILES INCLUDE REGEX "src/cli/.*")
set(QSOC_GUI_FILES ${PROJECT_FRONTEND_FILES})
list(FILTER QSOC_GUI_FILES INCLUDE REGEX "src/gui/.*")

function(qsoc_add_static_library name)
    if(${QT_VERSION_MAJOR} GREATER_EQUAL 6)
        qt_add_library(${name} STATIC ${ARGN})
    else()
        add_library(${name} STATIC ${ARGN})
    endif()
endfunction()

qsoc_add_static_library(qsoc_tui ${QSOC_TUI_FILES})
target_link_libraries(qsoc_tui PUBLIC qsoc_common Qt${QT_VERSION_MAJOR}::Gui Qt${QT_VERSION_MAJOR}::Svg ${CMARK_GFM_LIBRARIES})
target_include_directories(qsoc_tui SYSTEM PUBLIC "${CMARK_GFM_INCLUDE_DIRS}")
if(QSOC_USE_BUNDLED_CMARK_GFM)
    target_compile_definitions(qsoc_tui PUBLIC CMARK_GFM_STATIC_DEFINE CMARK_GFM_EXTENSIONS_STATIC_DEFINE)
endif()

qsoc_add_static_library(qsoc_cli ${QSOC_CLI_FILES})
target_link_libraries(qsoc_cli PUBLIC qsoc_tui qsoc_agent_client qsoc_smt)

qsoc_add_static_library(qsoc_gui ${QSOC_GUI_FILES} ${PROJECT_UI_FILES})
target_include_directories(qsoc_gui SYSTEM PUBLIC "${QSCHEMATIC_INCLUDE_DIRS}")
target_link_libraries(qsoc_gui PRIVATE Qt${QT_VERSION_MAJOR}::Qml)
target_link_libraries(qsoc_gui PUBLIC
    qsoc_common
    Qt${QT_VERSION_MAJOR}::PrintSupport
    Qt${QT_VERSION_MAJOR}::Svg
    Qt${QT_VERSION_MAJOR}::Widgets
    ${QT_LIBRARIES}
    ${QSCHEMATIC_LIBRARIES}
)

add_library(qsoc_core INTERFACE)
target_link_libraries(qsoc_core INTERFACE qsoc_cli qsoc_gui qsoc_agent)

function(qsoc_check_report_asset file expected)
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/resource/report/${file}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "The report asset ${file} does not match its pinned source.")
    endif()
endfunction()
qsoc_check_report_asset(DroidSansMono.ttf 12b552de765dc1265d64f9f5566649930dde4dba07da0251d9f92801e70a1047)
qsoc_check_report_asset(DroidSansMono.woff2 8b433702ed56190e73107178742439623da79cb8f53dd62a39a8f31c11d8cead)
qsoc_check_report_asset(DroidSansFallback.ttf 05d71b179ef97b82cf1bb91cef290c600a510f77f39b4964359e3ef88378c79d)
qsoc_check_report_asset(DroidSansFallback.woff2 125957a9ba65bf995487c36b77fbf4838229ee09212b90aab0b5eda77efa4569)
qsoc_check_report_asset(layout.js b1032b7cfd2a57c54c6f0e8369d7665e19a579954f7cd20a6dae28f1912ea0d7)

if(${QT_VERSION_MAJOR} GREATER_EQUAL 6)
    set(PROJECT_SOURCES
        "src/main.cpp"
        "${PROJECT_TS_FILES}"
        "${PROJECT_QRC_FILES}"
        "${PROJECT_DOC_QRC_FILES}"
    )
    qt_add_resources(PROJECT_SOURCES "${PROJECT_QRC_FILES}" "${PROJECT_DOC_QRC_FILES}")
    qt_add_executable(${PROJECT_NAME}
        MANUAL_FINALIZATION
        "${PROJECT_SOURCES}"
    )
    qt_add_lupdate(${PROJECT_NAME} TS_FILES "${APPONLY_TS_FILES}" SOURCES "${PROJECT_CPP_FILES}" "${PROJECT_H_FILES}" "${PROJECT_UI_FILES}")
    qt_add_lrelease(${PROJECT_NAME} TS_FILES "${PROJECT_TS_FILES}" QM_FILES_OUTPUT_VARIABLE QM_FILES)
    qt_add_resources(${PROJECT_NAME} "translations" PREFIX "/i18n" BASE "${CMAKE_CURRENT_BINARY_DIR}" FILES "${QM_FILES}")


    # The GUI is its own program; `qsoc gui` hands over to it.
    qt_add_resources(QSOC_GUI_SOURCES "${PROJECT_QRC_FILES}" src/gui/report/report.qrc)
    qt_add_executable(qsoc-gui MANUAL_FINALIZATION src/guimain.cpp ${QSOC_GUI_SOURCES})
    qt_add_resources(qsoc-gui "gui_translations" PREFIX "/i18n" BASE "${CMAKE_CURRENT_BINARY_DIR}" FILES "${QM_FILES}")
else()
    set(PROJECT_SOURCES
        "src/main.cpp"
        "${PROJECT_TS_FILES}"
        "${PROJECT_QRC_FILES}"
        "${PROJECT_DOC_QRC_FILES}"
    )
    qt5_add_resources(PROJECT_SOURCES "${PROJECT_QRC_FILES}" "${PROJECT_DOC_QRC_FILES}")
    if(ANDROID)
        add_library(${PROJECT_NAME} SHARED
            "${PROJECT_SOURCES}"
        )

    else()
        add_executable(${PROJECT_NAME}
            "${PROJECT_SOURCES}"
        )
    endif()
    qt5_add_lupdate(${PROJECT_NAME} TS_FILES "${APPONLY_TS_FILES}" SOURCES "${PROJECT_CPP_FILES}" "${PROJECT_H_FILES}" "${PROJECT_UI_FILES}")
    qt5_add_lrelease(${PROJECT_NAME} TS_FILES "${PROJECT_TS_FILES}" QM_FILES_OUTPUT_VARIABLE QM_FILES)
    qt5_add_resources(${PROJECT_NAME} "translations" PREFIX "/i18n" BASE "${CMAKE_CURRENT_BINARY_DIR}" FILES "${QM_FILES}")
endif()

include(cmake/UvmResources.cmake)

# The o200k_base table ships as published; the hash is tiktoken's expected_hash.
set(QSOC_O200K_TABLE "${CMAKE_CURRENT_SOURCE_DIR}/external/tiktoken/o200k_base.tiktoken")
file(SHA256 "${QSOC_O200K_TABLE}" QSOC_O200K_SHA256)
if(NOT QSOC_O200K_SHA256 STREQUAL "446a9538cb6c348e3516120d7c08b09f57c36495e2acfffe59a5bf8b0cfb1a2d")
    message(FATAL_ERROR "${QSOC_O200K_TABLE} does not match the published o200k_base SHA-256.")
endif()

target_include_directories(${PROJECT_NAME} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    qsoc_cli
)
add_dependencies(${PROJECT_NAME} qsoc-smt-worker qsoc-wave-worker qsoc-agentd qsoc-gui)

target_link_libraries(qsoc-gui PRIVATE qsoc_gui)
set_target_properties(qsoc-gui PROPERTIES
    WIN32_EXECUTABLE TRUE
    MACOSX_BUNDLE_GUI_IDENTIFIER com.vowstar.${PROJECT_NAME}
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
    MACOSX_BUNDLE TRUE
)

# App icon: doc/en/image/icon.svg is the single source of truth.
# Linux installs the SVG into the hicolor scalable theme. macOS and
# Windows derive .icns / .ico at build time so the repository keeps no
# generated binaries. CI provisions rsvg-convert + png2icns / icotool
# on the platforms that actually need them.
set(QSOC_ICON_SVG "${CMAKE_CURRENT_SOURCE_DIR}/doc/en/image/icon.svg")
set(QSOC_ICON_BUILD_DIR "${CMAKE_BINARY_DIR}/icons")
file(MAKE_DIRECTORY "${QSOC_ICON_BUILD_DIR}")

function(qsoc_render_icon_png size out_var)
    set(out "${QSOC_ICON_BUILD_DIR}/qsoc-${size}.png")
    add_custom_command(
        OUTPUT "${out}"
        COMMAND "${RSVG_CONVERT}" -w ${size} -h ${size} -o "${out}" "${QSOC_ICON_SVG}"
        DEPENDS "${QSOC_ICON_SVG}"
        COMMENT "Rendering qsoc icon ${size}x${size}"
        VERBATIM
    )
    set(${out_var} "${out}" PARENT_SCOPE)
endfunction()

if(APPLE)
    find_program(RSVG_CONVERT rsvg-convert)
    find_program(PNG2ICNS png2icns)
    if(NOT RSVG_CONVERT OR NOT PNG2ICNS)
        message(WARNING
            "macOS app icon skipped: install librsvg and libicns to bundle qsoc.icns")
    else()
        set(QSOC_MAC_ICON_SIZES 16 32 128 256 512 1024)
        set(QSOC_MAC_ICON_PNGS "")
        foreach(size IN LISTS QSOC_MAC_ICON_SIZES)
            qsoc_render_icon_png(${size} png_path)
            list(APPEND QSOC_MAC_ICON_PNGS "${png_path}")
        endforeach()
        set(QSOC_ICNS "${QSOC_ICON_BUILD_DIR}/qsoc.icns")
        add_custom_command(
            OUTPUT "${QSOC_ICNS}"
            COMMAND "${PNG2ICNS}" "${QSOC_ICNS}" ${QSOC_MAC_ICON_PNGS}
            DEPENDS ${QSOC_MAC_ICON_PNGS}
            COMMENT "Bundling qsoc.icns"
            VERBATIM
        )
        set_source_files_properties("${QSOC_ICNS}" PROPERTIES
            MACOSX_PACKAGE_LOCATION "Resources"
            GENERATED TRUE
        )
        target_sources(qsoc-gui PRIVATE "${QSOC_ICNS}")
        set_target_properties(qsoc-gui PROPERTIES
            MACOSX_BUNDLE_ICON_FILE qsoc.icns
        )
    endif()
endif()

if(WIN32)
    find_program(RSVG_CONVERT rsvg-convert)
    find_program(ICOTOOL icotool)
    if(NOT RSVG_CONVERT OR NOT ICOTOOL)
        message(WARNING
            "Windows app icon skipped: install librsvg and icoutils to bundle qsoc.ico")
    else()
        set(QSOC_WIN_ICON_SIZES 16 32 48 64 128 256)
        set(QSOC_WIN_ICON_PNGS "")
        foreach(size IN LISTS QSOC_WIN_ICON_SIZES)
            qsoc_render_icon_png(${size} png_path)
            list(APPEND QSOC_WIN_ICON_PNGS "${png_path}")
        endforeach()
        set(QSOC_ICO "${QSOC_ICON_BUILD_DIR}/qsoc.ico")
        add_custom_command(
            OUTPUT "${QSOC_ICO}"
            COMMAND "${ICOTOOL}" -c -o "${QSOC_ICO}" ${QSOC_WIN_ICON_PNGS}
            DEPENDS ${QSOC_WIN_ICON_PNGS}
            COMMENT "Bundling qsoc.ico"
            VERBATIM
        )
        add_custom_target(qsoc_win_icon DEPENDS "${QSOC_ICO}")
        foreach(target ${PROJECT_NAME} qsoc-gui)
            target_sources(${target} PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/resource/icons/qsoc.rc")
            add_dependencies(${target} qsoc_win_icon)
        endforeach()
        # The .rc references qsoc.ico without a path; tell windres to look
        # inside the build-dir output directory where the .ico is generated.
        set_source_files_properties(
            "${CMAKE_CURRENT_SOURCE_DIR}/resource/icons/qsoc.rc"
            PROPERTIES COMPILE_FLAGS "-I\"${QSOC_ICON_BUILD_DIR}\""
        )
    endif()
endif()

install(TARGETS ${PROJECT_NAME} qsoc-gui
    BUNDLE DESTINATION .
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")

install(FILES external/z3/LICENSE.txt
    DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/licenses/qsoc"
    RENAME z3.txt)
install(FILES external/tiktoken/LICENSE
    DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/licenses/qsoc"
    RENAME tiktoken.txt)
install(FILES resource/license/droid-fonts.txt resource/license/elkjs.txt
    resource/license/elkjs-sources.txt resource/license/libfst.txt
    DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/licenses/qsoc")
install(FILES external/zlib/LICENSE
    DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/licenses/qsoc"
    RENAME zlib.txt)

if(UNIX AND NOT APPLE)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/resource/qsoc.desktop"
        DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/applications")
    install(FILES "${QSOC_ICON_SVG}"
        RENAME qsoc.svg
        DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/icons/hicolor/scalable/apps")
endif()

if(QT_VERSION_MAJOR EQUAL 6)
    qt_finalize_executable(${PROJECT_NAME})
    qt_finalize_executable(qsoc-gui)
endif()

# Clang-format
find_program(CLANG_FORMAT NAMES clang-format)
if(CLANG_FORMAT)
    message(STATUS "Found clang-format: ${CLANG_FORMAT}")
    add_custom_target(
        clang-format
        COMMAND ${CLANG_FORMAT} -i -style=file ${PROJECT_CPP_FILES} ${PROJECT_H_FILES} ${CMAKE_CURRENT_LIST_DIR}/test/*.cpp ${CMAKE_CURRENT_LIST_DIR}/test/*.h
        WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
    )
endif()

# Clang-tidy
if (ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY_COMMAND NAMES clang-tidy)
    if(NOT CLANG_TIDY_COMMAND)
        message(WARNING "clang-tidy is not found!")
        set(CMAKE_CXX_CLANG_TIDY "" CACHE STRING "" FORCE)
    else()
        message(STATUS "Found clang-tidy: ${CLANG_TIDY_COMMAND}")
        set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_COMMAND}")
    endif()
    # Files generated by MOC, RCC, and UIC may produce clang-tidy warnings.
    # We generate a dummy .clang-tidy file in the binary directory that
    # disables all clang-tidy checks except one that will never match.
    # This one check is necessary; clang-tidy reports an error when no checks
    # are enabled.
    # Since the Qt code generators will generate source files in the binary
    # tree, clang-tidy will load the configuration from this dummy file when
    # the sources are built.
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/.clang-tidy"
        "---\n"
        "Checks: '-*,llvm-twine-local'\n"
        "...\n")
endif()

# Cppcheck (faster alternative to clang-tidy)
find_program(CPPCHECK_COMMAND NAMES cppcheck)
if(CPPCHECK_COMMAND)
    message(STATUS "Found cppcheck: ${CPPCHECK_COMMAND}")
    # Analyse the platform this build targets. Without a platform define cppcheck
    # only ever sees the non-UNIX side of every Q_OS_UNIX block, so the POSIX
    # process-group, signal and path code is never checked.
    if(UNIX)
        set(CPPCHECK_PLATFORM_DEFINES -DQ_OS_UNIX)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            list(APPEND CPPCHECK_PLATFORM_DEFINES -DQ_OS_LINUX)
        endif()
    else()
        set(CPPCHECK_PLATFORM_DEFINES -DQ_OS_WIN)
    endif()
    add_custom_target(
        cppcheck
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/cppcheck
        COMMAND ${CPPCHECK_COMMAND}
            --enable=all
            --error-exitcode=1
            --inconclusive
            --max-ctu-depth=0
            --check-level=exhaustive
            --library=qt
            --inline-suppr
            ${CPPCHECK_PLATFORM_DEFINES}
            --suppressions-list=${CMAKE_CURRENT_SOURCE_DIR}/.cppcheck-suppressions
            --cppcheck-build-dir=${CMAKE_BINARY_DIR}/cppcheck
            -I${CMAKE_CURRENT_SOURCE_DIR}/src
            -I${CMAKE_CURRENT_SOURCE_DIR}/test
            -I${CMAKE_CURRENT_SOURCE_DIR}/external/libfst
            -I${CMAKE_BINARY_DIR}
            -I${CMAKE_BINARY_DIR}/qsoc_tui_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_cli_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_gui_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_platform_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_smt_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_agent_protocol_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_agent_client_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_common_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_agent_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc-agentd_autogen/include
            -I${CMAKE_BINARY_DIR}/qsoc_autogen/include
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/test
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Running cppcheck static analysis on src and test directories"
    )
else()
    message(STATUS "cppcheck not found, install it for faster static analysis")
endif()

# Doxygen
if (ENABLE_DOXYGEN)
    # check if Doxygen is installed
    find_package(Doxygen)
    if (DOXYGEN_FOUND)
        # doxygen_add_docs required cmake version minimum 3.9.
        cmake_minimum_required(VERSION 3.9)
        set(DOXYGEN_RECURSIVE YES)
        set(DOXYGEN_GENERATE_LATEX YES)
        set(DOXYGEN_USE_MDFILE_AS_MAINPAGE README.md)
        set(DOXYGEN_FULL_PATH_NAMES NO)
        doxygen_add_docs(doc_doxygen
            ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/README.md
            ALL
            WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
            COMMENT "Generating API documentation with Doxygen")
    else()
        message("Doxygen need to be installed to generate the doxygen documentation")
    endif()
    if (NOT DOXYGEN_DOT_FOUND)
        message(FATAL_ERROR "Command `dot` not found.  Please install graphviz.")
    endif()
endif()

# Testing
if (ENABLE_UNIT_TEST)
    enable_testing()
    add_test(NAME test_cmd_version COMMAND ${PROJECT_NAME} -v)
    add_subdirectory(test)
endif()

# Add SPDX headers to source files if enabled
if(ENABLE_SPDX_HEADERS)
    include(AddSpdxHeaders)
    add_spdx_headers(TARGET ${PROJECT_NAME})
endif()

if(ENABLE_TEST_CLEANUP)
    add_definitions(-DENABLE_TEST_CLEANUP)
endif()
