cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

if(APPLE)
  enable_language(Swift OBJC OBJCXX)
endif()

# Fix for Debian packaging
set(CPACK_PACKAGE_CONTACT "Maintainer <maintainer@example.com>")

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" ON)
option(ENABLE_QT "Use Qt functionality" ON)
if(APPLE)
  option(BUNDLE_LIBMPV "Copy libmpv and its dependencies into the installed plugin" ON)
endif()

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)
endif()

set(PLUGIN_SOURCES src/plugin-main.cpp src/obs-mpv-source.cpp src/hdr-lut.cpp)

if(ENABLE_QT)
  find_package(Qt6 COMPONENTS Widgets Core QUIET)
  if(Qt6_FOUND)
    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Core Qt6::Widgets)
  else()
    find_package(Qt5 COMPONENTS Widgets Core REQUIRED)
    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt5::Core Qt5::Widgets)
  endif()

  # Crucial for finding <QtWidgets/...> on some platforms
  target_include_directories(
    ${CMAKE_PROJECT_NAME}
    PRIVATE ${Qt6Widgets_INCLUDE_DIRS} ${Qt5Widgets_INCLUDE_DIRS} ${Qt6Core_INCLUDE_DIRS} ${Qt5Core_INCLUDE_DIRS}
  )

  if(APPLE)
    # macOS often needs these for headers like <QtWidgets/QDockWidget>
    target_include_directories(
      ${CMAKE_PROJECT_NAME}
      PRIVATE ${Qt6Widgets_INCLUDE_DIRS}/QtWidgets ${Qt5Widgets_INCLUDE_DIRS}/QtWidgets
    )
  endif()

  target_compile_options(
    ${CMAKE_PROJECT_NAME}
    PRIVATE $<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-quoted-include-in-framework-header -Wno-comma>
  )
  set_target_properties(
    ${CMAKE_PROJECT_NAME}
    PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON
  )

  list(APPEND PLUGIN_SOURCES src/mpv-dock.cpp src/mpv-sub-dialog.cpp src/playlist-table-widget.cpp)
endif()

target_sources(${CMAKE_PROJECT_NAME} PRIVATE ${PLUGIN_SOURCES})

if(WIN32)
  set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib" ".dll" ".dll.a")
  set(MPV_PATH "${CMAKE_CURRENT_SOURCE_DIR}/libmpv")
  find_path(MPV_INCLUDE_DIR mpv/client.h HINTS ${MPV_PATH}/include)
  find_library(MPV_LIBRARY NAMES mpv libmpv mpv-2 libmpv-2 HINTS ${MPV_PATH})
  message(STATUS "Windows MPV_INCLUDE_DIR: ${MPV_INCLUDE_DIR}")
  message(STATUS "Windows MPV_LIBRARY: ${MPV_LIBRARY}")
  target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${MPV_INCLUDE_DIR})
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${MPV_LIBRARY})

  # OBS also looks for dependencies next to the plugin
  find_file(MPV_RUNTIME_DLL NAMES libmpv-2.dll mpv-2.dll HINTS ${MPV_PATH} NO_DEFAULT_PATH)
  if(NOT MPV_RUNTIME_DLL)
    message(FATAL_ERROR "libmpv-2.dll was not found in ${MPV_PATH}. The plugin cannot be loaded without it.")
  endif()
  install(FILES "${MPV_RUNTIME_DLL}" DESTINATION "${CMAKE_PROJECT_NAME}/bin/64bit")
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(MPV REQUIRED mpv)
  # Not MPV_INCLUDE_DIRS: it is empty if pkg-config cannot find a dependency of
  # libmpv, for example libarchive of Homebrew
  find_path(MPV_INCLUDE_DIR mpv/client.h HINTS ${MPV_INCLUDEDIR} ${MPV_INCLUDE_DIRS} REQUIRED)
  find_library(MPV_LIBRARY NAMES mpv HINTS ${MPV_LIBDIR} ${MPV_LIBRARY_DIRS} REQUIRED)
  target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${MPV_INCLUDE_DIR})
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${MPV_LIBRARY})
endif()

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})
