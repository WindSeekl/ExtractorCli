cmake_minimum_required(VERSION 3.10)
project(ExtractorCli VERSION 1.0.0)

set(VCPKG_TARGET_TRIPLET "x64-windows" CACHE STRING "vcpkg target triplet")
set(VCPKG_BASE "${PROJECT_SOURCE_DIR}/vcpkg_installed/${VCPKG_TARGET_TRIPLET}"
    CACHE PATH "Path to the installed vcpkg triplet")
set(VCPKG_INC  "${VCPKG_BASE}/include")
set(VCPKG_LIB  "${VCPKG_BASE}/lib")

# Force CMake to find packages in vcpkg-installed
list(APPEND CMAKE_PREFIX_PATH "${VCPKG_BASE}")
set(CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake" ${CMAKE_MODULE_PATH})
include(QtRuntimeLibraryFunction) 

set(BUILD_TESTS OFF CACHE BOOL "Build tests")

if(MSVC)
    # Aggressive compatibility for legacy OSG headers with MSVC 2026
    add_compile_options(/permissive)
    add_compile_options(/Zc:twoPhase-)
    add_compile_options(/EHsc)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

configure_file(
        "${PROJECT_SOURCE_DIR}/include/Commons/Version.h.in"
        "${PROJECT_SOURCE_DIR}/include/Commons/Version.h"
)

# nlohmann_json
find_package(nlohmann_json REQUIRED)

# Manual target definitions
add_library(osg::osg UNKNOWN IMPORTED)
set_target_properties(osg::osg PROPERTIES 
    IMPORTED_LOCATION "${VCPKG_LIB}/osg.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${VCPKG_INC}")

add_library(osg::osgDB UNKNOWN IMPORTED)
set_target_properties(osg::osgDB PROPERTIES 
    IMPORTED_LOCATION "${VCPKG_LIB}/osgDB.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${VCPKG_INC}")

add_library(osg::osgUtil UNKNOWN IMPORTED)
set_target_properties(osg::osgUtil PROPERTIES 
    IMPORTED_LOCATION "${VCPKG_LIB}/osgUtil.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${VCPKG_INC}")

add_library(osg::osgGA UNKNOWN IMPORTED)
set_target_properties(osg::osgGA PROPERTIES
    IMPORTED_LOCATION "${VCPKG_LIB}/osgGA.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${VCPKG_INC}")

add_library(osg::osgViewer UNKNOWN IMPORTED)
set_target_properties(osg::osgViewer PROPERTIES
    IMPORTED_LOCATION "${VCPKG_LIB}/osgViewer.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${VCPKG_INC}")

add_library(OpenThreads::OpenThreads UNKNOWN IMPORTED)
set_target_properties(OpenThreads::OpenThreads PROPERTIES
    IMPORTED_LOCATION "${VCPKG_LIB}/OpenThreads.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${VCPKG_INC}")

add_library(GDAL::GDAL UNKNOWN IMPORTED)
set_target_properties(GDAL::GDAL PROPERTIES 
    IMPORTED_LOCATION "${VCPKG_LIB}/gdal.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${VCPKG_INC}")

add_subdirectory(thirdparty)
add_subdirectory(src/CesiumMath)
add_subdirectory(src/CesiumGLTF)
add_subdirectory(src/Commons)
add_subdirectory(src/OSGConvert)
add_subdirectory(src/ExtractorCli)
