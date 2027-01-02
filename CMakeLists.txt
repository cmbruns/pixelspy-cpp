cmake_minimum_required(VERSION 3.16)
project(PixelSpyCpp VERSION 2.0.0 LANGUAGES C CXX)
set(PIXELSPY_VERSION "2.0.0a")

# C++ PixelSpy, built one piece at a time with (python)PixelSpy as
# the north star.  Dependencies we build ourselves (libjpeg-turbo);
# Qt is consumed as official prebuilt binaries, never built here.

# Version + git hash baked in at compile time (no assume-unchanged
# file): cmake/version.h.in -> build/version.h, regenerated when
# HEAD moves.
find_package(Git QUIET)
add_custom_command(
  OUTPUT ${CMAKE_BINARY_DIR}/version.h
  COMMAND ${CMAKE_COMMAND}
    -DPIXELSPY_VERSION=${PIXELSPY_VERSION}
    -DGIT_EXECUTABLE=${GIT_EXECUTABLE}
    -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
    -DOUTPUT=${CMAKE_BINARY_DIR}/version.h
    -P ${CMAKE_SOURCE_DIR}/cmake/version.cmake
  DEPENDS ${CMAKE_SOURCE_DIR}/cmake/version.cmake
          ${CMAKE_SOURCE_DIR}/.git/HEAD
  COMMENT "Baking version and git hash")
add_custom_target(pixelspy_version DEPENDS ${CMAKE_BINARY_DIR}/version.h)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32)
  # windows.h min/max macros break std::min/std::max everywhere.
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# NASM is required: libjpeg-turbo's SIMD (the fast decode this
# project exists to measure) is written in NASM assembly.  Without
# it the build would silently fall back to slow C routines, so
# absence is a configure-time failure, not a warning.
find_program(NASM_EXECUTABLE
  NAMES nasm nasm.exe
  HINTS
    "$ENV{ProgramFiles}/NASM"
    "$ENV{ProgramFiles\(x86\)}/NASM"
  DOC "Path to the NASM assembler, required for libjpeg-turbo SIMD"
)
if(NOT NASM_EXECUTABLE)
  message(FATAL_ERROR
    "NASM not found.  libjpeg-turbo SIMD requires NASM; "
    "install it (https://www.nasm.us/) or set NASM_EXECUTABLE "
    "to its full path.")
endif()
message(STATUS "Found NASM: ${NASM_EXECUTABLE}")
set_property(CACHE NASM_EXECUTABLE PROPERTY ADVANCED OFF)

# Build our own libjpeg-turbo, pinned, static, SIMD mandatory.
# Deliberately NOT find_package(JPEG): no system or pre-existing
# libjpeg-turbo may leak into this build.  libjpeg-turbo refuses
# add_subdirectory()/FetchContent integration; ExternalProject_Add
# is its sanctioned route.
include(ExternalProject)
set(LIBJPEG_TURBO_INSTALL_DIR
    "${CMAKE_BINARY_DIR}/libjpeg-turbo-install")
# The imported target's include dir must exist at configure time,
# before the external build installs into it.
file(MAKE_DIRECTORY "${LIBJPEG_TURBO_INSTALL_DIR}/include")
if(WIN32)
  set(_jpeg_static_lib
      "${LIBJPEG_TURBO_INSTALL_DIR}/lib/jpeg-static.lib")
else()
  set(_jpeg_static_lib
      "${LIBJPEG_TURBO_INSTALL_DIR}/lib/libjpeg.a")
endif()
ExternalProject_Add(libjpeg_turbo_external
  GIT_REPOSITORY https://github.com/libjpeg-turbo/libjpeg-turbo.git
  GIT_TAG        3.1.2   # pinned; bump deliberately
  GIT_SHALLOW    TRUE
  CMAKE_ARGS
    -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}
    -DCMAKE_INSTALL_PREFIX=${LIBJPEG_TURBO_INSTALL_DIR}
    -DENABLE_STATIC=ON
    -DENABLE_SHARED=OFF
    -DWITH_SIMD=ON
    -DWITH_TURBOJPEG=OFF
    -DCMAKE_ASM_NASM_COMPILER=${NASM_EXECUTABLE}
  BUILD_BYPRODUCTS ${_jpeg_static_lib}
  # Quiet rebuilds: logs to files, shown only on failure.
  LOG_CONFIGURE TRUE
  LOG_BUILD TRUE
  LOG_INSTALL TRUE
  LOG_OUTPUT_ON_FAILURE TRUE
)

# Import the built static library as JPEG::JPEG so the rest of
# the build never knows how libjpeg arrived.
add_library(JPEG::JPEG STATIC IMPORTED GLOBAL)
add_dependencies(JPEG::JPEG libjpeg_turbo_external)
set_target_properties(JPEG::JPEG PROPERTIES
  IMPORTED_LOCATION ${_jpeg_static_lib}
  INTERFACE_INCLUDE_DIRECTORIES
    ${LIBJPEG_TURBO_INSTALL_DIR}/include
)

add_library(jpeg_load STATIC src/jpeg_load.cpp)
# jpeg_load compiles against the external install's headers, so
# it must wait for that build -- otherwise parallel builds race
# and jpeg_load.lib never appears (measured on Windows).
add_dependencies(jpeg_load libjpeg_turbo_external)
target_link_libraries(jpeg_load PUBLIC JPEG::JPEG)

add_executable(pixelspy_load_jpeg src/main.cpp)
target_link_libraries(pixelspy_load_jpeg PRIVATE jpeg_load)

# Qt: official prebuilt binaries.  Hint the standard installer
# layouts (C: and O:) so a default install is found without
# CMAKE_PREFIX_PATH on the command line.
file(GLOB _qt_prefixes
  "C:/Qt/6.*/msvc2022_64" "O:/Qt/6.*/msvc2022_64")
list(APPEND CMAKE_PREFIX_PATH ${_qt_prefixes})
find_package(Qt6 COMPONENTS Widgets OpenGLWidgets Gui OpenGL)
if(Qt6_FOUND)
  set(CMAKE_AUTOMOC ON)
  # uic: ui/*.ui -> ui_*.h in the build dir, generated code.
  set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)
  set(CMAKE_AUTOUIC_SEARCH_PATHS ${CMAKE_CURRENT_SOURCE_DIR}/src/ui)
  add_executable(pixelspy_qt_load src/qt_main.cpp)
  target_link_libraries(pixelspy_qt_load PRIVATE jpeg_load Qt6::Widgets)
  add_executable(pixelspy_gl_load src/gl_main.cpp)
  target_link_libraries(pixelspy_gl_load PRIVATE jpeg_load
                        Qt6::Widgets Qt6::OpenGLWidgets)
  find_package(OpenGL)
  if(OpenGL_FOUND)
    add_executable(pixelspy_native_gl_load
                   src/native_gl_main.cpp src/native_gl.cpp)
    target_link_libraries(pixelspy_native_gl_load PRIVATE jpeg_load
                          Qt6::Widgets Qt6::OpenGLWidgets
                          OpenGL::GL)
    if(UNIX AND NOT APPLE)
      target_link_libraries(pixelspy_native_gl_load PRIVATE X11)
    endif()
    # The app itself: fastest first light, structure bolted on
    # after, never intercepting the load flow.
    # Embedded GLSL for release: generated header from glsl/*,
# same files dev builds read from disk.
file(GLOB _glsl_files CONFIGURE_DEPENDS
     ${CMAKE_CURRENT_SOURCE_DIR}/src/glsl/*.vert
     ${CMAKE_CURRENT_SOURCE_DIR}/src/glsl/*.frag)
set(_glsl_embedded ${CMAKE_CURRENT_BINARY_DIR}/glsl_embedded.h)
add_custom_command(OUTPUT ${_glsl_embedded}
  COMMAND ${CMAKE_COMMAND} -DOUT=${_glsl_embedded}
          -DGLSL_DIR=${CMAKE_CURRENT_SOURCE_DIR}/src/glsl
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_glsl.cmake
  DEPENDS ${_glsl_files}
          ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_glsl.cmake
  COMMENT "Embedding GLSL shaders")
add_executable(pixelspy src/pixelspy_main.cpp src/resources.qrc src/native_gl.cpp
                   src/image_widget_gl.h src/recent_file.h src/feature_toggles.h src/image_load.h src/shader_compile.h
                   src/shader_source.h
                   src/ui/vimage.ui ${_glsl_embedded}
                   ${CMAKE_BINARY_DIR}/version.h)
add_dependencies(pixelspy pixelspy_version)
target_include_directories(pixelspy PRIVATE ${CMAKE_BINARY_DIR})
target_compile_definitions(pixelspy PRIVATE
  $<$<CONFIG:Release>:PIXELSPY_EMBED_SHADERS>)
target_include_directories(pixelspy PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR})
# Qt plugin dir for loader-thread preload experiment.
get_target_property(_qmake Qt6::qmake IMPORTED_LOCATION)
get_filename_component(_qt_bin ${_qmake} DIRECTORY)
target_compile_definitions(pixelspy PRIVATE
  PIXELSPY_QT_PLUGIN_DIR="${_qt_bin}/../plugins")
    target_link_libraries(pixelspy PRIVATE $<$<PLATFORM_ID:Windows>:dwmapi> jpeg_load
                          Qt6::Widgets Qt6::OpenGLWidgets
                          OpenGL::GL)
    if(UNIX AND NOT APPLE)
      target_link_libraries(pixelspy PRIVATE $<$<PLATFORM_ID:Windows>:dwmapi> X11)
    endif()
    # A/B variant: QGuiApplication + QOpenGLWindow, no Widgets.
    # First light only; structure bolts on after.
    # Pre-main probes: same main, different DLL baggage.
add_executable(pixelspy_raster src/pixelspy_raster_main.cpp)
target_link_libraries(pixelspy_raster PRIVATE jpeg_load
    Qt6::Widgets)
add_executable(pixelspy_gl_builder src/gl_builder_main.cpp)
target_link_libraries(pixelspy_gl_builder PRIVATE
    Qt6::Widgets Qt6::OpenGLWidgets)
add_executable(probe_noqt src/probe_main.cpp)
add_executable(probe_qtcore src/probe_main.cpp)
target_link_libraries(probe_qtcore PRIVATE Qt6::Core)
add_executable(probe_qtwidgets src/probe_main.cpp)
target_link_libraries(probe_qtwidgets PRIVATE Qt6::Widgets Qt6::OpenGLWidgets)
add_executable(pixelspy_fast src/pixelspy_fast_main.cpp
                   src/native_gl.cpp)
    target_link_libraries(pixelspy_fast PRIVATE jpeg_load
                          Qt6::Gui Qt6::OpenGL OpenGL::GL)
    if(UNIX AND NOT APPLE)
      target_link_libraries(pixelspy_fast PRIVATE X11)
    endif()
    # Visual Studio: F5 runs pixelspy on hopper.jpg by default,
    # no clicking around in project properties.
    set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT pixelspy)
    foreach(_app pixelspy pixelspy_fast)
      set_target_properties(${_app} PROPERTIES
        VS_DEBUGGER_COMMAND_ARGUMENTS
          "${CMAKE_CURRENT_SOURCE_DIR}/test/hopper.jpg"
        VS_DEBUGGER_WORKING_DIRECTORY
          "${CMAKE_CURRENT_SOURCE_DIR}")
    endforeach()

  endif()
else()
  message(STATUS "Qt6 not found; Qt pieces not built")
endif()

if(DEFINED CACHE{QT_ADDITIONAL_HOST_PACKAGES_PREFIX_PATH})
  set_property(CACHE QT_ADDITIONAL_HOST_PACKAGES_PREFIX_PATH PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{QT_ADDITIONAL_PACKAGES_PREFIX_PATH})
  set_property(CACHE QT_ADDITIONAL_PACKAGES_PREFIX_PATH PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6CoreTools_DIR})
  set_property(CACHE Qt6CoreTools_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6Core_DIR})
  set_property(CACHE Qt6Core_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6EntryPointPrivate_DIR})
  set_property(CACHE Qt6EntryPointPrivate_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6GuiTools_DIR})
  set_property(CACHE Qt6GuiTools_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6Gui_DIR})
  set_property(CACHE Qt6Gui_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6OpenGLWidgets_DIR})
  set_property(CACHE Qt6OpenGLWidgets_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6OpenGL_DIR})
  set_property(CACHE Qt6OpenGL_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6WidgetsTools_DIR})
  set_property(CACHE Qt6WidgetsTools_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6Widgets_DIR})
  set_property(CACHE Qt6Widgets_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{Qt6ZlibPrivate_DIR})
  set_property(CACHE Qt6ZlibPrivate_DIR PROPERTY ADVANCED ON)
endif()
if(DEFINED CACHE{WINDEPLOYQT_EXECUTABLE})
  set_property(CACHE WINDEPLOYQT_EXECUTABLE PROPERTY ADVANCED ON)
endif()

enable_testing()
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME load_hopper
    COMMAND Python3::Interpreter
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_load_hopper.py
            $<TARGET_FILE:pixelspy_load_jpeg>
            ${CMAKE_CURRENT_SOURCE_DIR}/test/hopper.jpg)
endif()
