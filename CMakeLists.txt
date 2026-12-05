cmake_minimum_required(VERSION 3.25)

# Use the bundled vcpkg submodule unless a toolchain was given on the command line.
if(NOT CMAKE_TOOLCHAIN_FILE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vcpkg/scripts/buildsystems/vcpkg.cmake")
    set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vcpkg/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
endif()
if(NOT VCPKG_TARGET_TRIPLET)
    set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")
endif()

project(QuickView LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Static CRT for a single portable binary
cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(QUICKVIEW_SOURCES
    QuickView/main.cpp
    QuickView/AppContext.cpp
    QuickView/AppStrings.cpp
    QuickView/AsyncJob.cpp
    QuickView/AvifAnimator.cpp
    QuickView/BootPreloader.cpp
    QuickView/ColorMath.cpp
    QuickView/CompositionEngine.cpp
    QuickView/ContextMenu.cpp
    QuickView/DisplayColorInfo.cpp
    QuickView/exif.cpp
    QuickView/FileAssociationManager.cpp
    QuickView/FileNavigator.cpp
    QuickView/GeekContextMenu.cpp
    QuickView/GeekGlass.cpp
    QuickView/GeekIconData.cpp
    QuickView/GeekIconLibrary.cpp
    QuickView/GeekIconRenderer.cpp
    QuickView/HeavyLanePool.cpp
    QuickView/IcoDecoder.cpp
    QuickView/ImageEngine.cpp
    QuickView/ImageLoader.cpp
    QuickView/ImageLoaderSimd.cpp
    QuickView/JxlAnimator.cpp
    QuickView/MiniTiff.cpp
    QuickView/MiniTiffCmyk.cpp
    QuickView/MiniTiffLzw.cpp
    QuickView/pch.cpp
    QuickView/PreviewExtractor.cpp
    QuickView/RenderEngine.cpp
    QuickView/StringUtils.cpp
    QuickView/ThemePalette.cpp
    QuickView/TileManager.cpp
    QuickView/TileMemoryManager.cpp
    QuickView/TileScheduler.cpp
    QuickView/UIRenderer.cpp
    QuickView/WebmAnimator.cpp
    QuickView/Mp4Animator.cpp
    QuickView/WebPAnimator.cpp
    QuickView/WuffsImpl.cpp
    QuickView/QuickView.rc
)

add_executable(QuickView WIN32 ${QUICKVIEW_SOURCES})
set_target_properties(QuickView PROPERTIES OUTPUT_NAME QuickViewLite)
target_include_directories(QuickView PRIVATE QuickView)
target_compile_definitions(QuickView PRIVATE UNICODE _UNICODE)

set_source_files_properties(QuickView/WuffsImpl.cpp QuickView/ImageLoaderSimd.cpp
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
target_precompile_headers(QuickView PRIVATE $<$<COMPILE_LANGUAGE:CXX>:pch.h>)

if(MSVC)
    target_compile_options(QuickView PRIVATE /W4 /utf-8 /permissive- /Zc:__cplusplus /bigobj /MP)
    target_compile_options(QuickView PRIVATE $<$<CONFIG:Release>:/O2 /Gw /Gy /GL>)
    target_link_options(QuickView PRIVATE /MANIFEST:NO /STACK:4194304
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>)
endif()

find_package(libjpeg-turbo CONFIG REQUIRED)
find_package(hwy CONFIG REQUIRED)
find_package(WebP CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(libavif CONFIG REQUIRED)
find_package(unofficial-libvpx CONFIG REQUIRED)
find_package(unofficial-libwebm CONFIG REQUIRED)
find_package(libyuv CONFIG REQUIRED)

# libjxl and its static dependencies: the vcpkg port has no CMake config, so
# the static libraries are imported by hand.
set(_QV_VCPKG_LIBDIR "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg_installed/${VCPKG_TARGET_TRIPLET}")
function(qv_import_static target name)
    find_library(${target}_REL NAMES ${name} PATHS "${_QV_VCPKG_LIBDIR}/lib" NO_DEFAULT_PATH REQUIRED)
    find_library(${target}_DBG NAMES ${name} ${name}d PATHS "${_QV_VCPKG_LIBDIR}/debug/lib" NO_DEFAULT_PATH)
    if(NOT ${target}_DBG)
        set(${target}_DBG "${${target}_REL}")
    endif()
    add_library(${target} STATIC IMPORTED)
    set_target_properties(${target} PROPERTIES
        IMPORTED_LOCATION_RELEASE "${${target}_REL}"
        IMPORTED_LOCATION_DEBUG "${${target}_DBG}"
        MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release
        MAP_IMPORTED_CONFIG_MINSIZEREL Release)
endfunction()
qv_import_static(qv_jxl jxl)
qv_import_static(qv_jxl_threads jxl_threads)
qv_import_static(qv_jxl_cms jxl_cms)
qv_import_static(qv_brotlicommon brotlicommon)
qv_import_static(qv_brotlidec brotlidec)
set_target_properties(qv_jxl PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${_QV_VCPKG_LIBDIR}/include"
    INTERFACE_COMPILE_DEFINITIONS "JXL_STATIC_DEFINE;JXL_THREADS_STATIC_DEFINE;JXL_CMS_STATIC_DEFINE")

target_link_libraries(QuickView PRIVATE
    avif
    unofficial::libvpx::libvpx
    unofficial::libwebm::libwebm
    yuv
    qv_jxl qv_jxl_threads qv_jxl_cms qv_brotlidec qv_brotlicommon
    libjpeg-turbo::turbojpeg-static
    hwy::hwy
    WebP::webpdemux
    WebP::webpdecoder
    ZLIB::ZLIB
    d2d1.lib d3d11.lib dxgi.lib dcomp.lib dwrite.lib windowscodecs.lib
    shcore.lib shlwapi.lib shell32.lib comctl32.lib dwmapi.lib
    mfplat.lib mfreadwrite.lib mfuuid.lib propsys.lib
)
