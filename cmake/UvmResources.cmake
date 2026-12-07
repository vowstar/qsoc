# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

set(QSOC_SYSTEM_UVM_ROOT "")
if(QSOC_PREFER_SYSTEM_LIBS)
    find_path(QSOC_UVM_ROOT NAMES src/uvm_pkg.sv
        HINTS
            /usr/share/uvm-core
            /usr/share/systemrdl/uvm-core
            /usr/local/share/uvm-core)
    if(QSOC_UVM_ROOT)
        set(QSOC_SYSTEM_UVM_ROOT "${QSOC_UVM_ROOT}")
    endif()
endif()
if(QSOC_SYSTEM_UVM_ROOT)
    set(UVM_ROOT "${QSOC_SYSTEM_UVM_ROOT}")
    message(STATUS "Use system UVM resources: ${UVM_ROOT}")
else()
    set(UVM_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/external/uvm-core")
    message(STATUS "Use bundled UVM resources: ${UVM_ROOT}")
endif()
if(NOT EXISTS "${UVM_ROOT}/src/uvm_pkg.sv")
    message(FATAL_ERROR "Missing UVM core resources at ${UVM_ROOT}. Install a system uvm-core package or run git submodule update --init --recursive.")
endif()
file(GLOB_RECURSE UVM_FILES CONFIGURE_DEPENDS RELATIVE "${UVM_ROOT}"
    "${UVM_ROOT}/src/*" "${UVM_ROOT}/compat/*")
list(APPEND UVM_FILES LICENSE.txt NOTICE.txt README.md DEVIATIONS.md)
list(SORT UVM_FILES)
set(UVM_QRC "<RCC><qresource prefix=\"/uvm-core\">\n")
foreach(UVM_FILE IN LISTS UVM_FILES)
    string(REPLACE "&" "&amp;" UVM_SOURCE_PATH "${UVM_ROOT}/${UVM_FILE}")
    string(REPLACE "<" "&lt;" UVM_SOURCE_PATH "${UVM_SOURCE_PATH}")
    string(REPLACE ">" "&gt;" UVM_SOURCE_PATH "${UVM_SOURCE_PATH}")
    string(APPEND UVM_QRC "<file alias=\"${UVM_FILE}\">${UVM_SOURCE_PATH}</file>\n")
endforeach()
string(APPEND UVM_QRC "</qresource></RCC>\n")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/uvm_core.qrc" CONTENT "${UVM_QRC}" @ONLY)
target_sources(qsoc_common PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/uvm_core.qrc")
