cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" ON)
option(ENABLE_QT "Use Qt functionality" ON)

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

if(ENABLE_QT)
  find_package(Qt6 COMPONENTS Widgets Core)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Core Qt6::Widgets)
  target_compile_options(
    ${CMAKE_PROJECT_NAME}
    PRIVATE $<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-quoted-include-in-framework-header -Wno-comma>
  )
  set_target_properties(
    ${CMAKE_PROJECT_NAME}
    PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON
  )
endif()

# FFmpeg: ReelFlow decodes clips itself (frame-accurate trims, slow motion).
set(
  _reelflow_ffmpeg_libs
  avformat
  avcodec
  avutil
  swresample
  swscale
)
if(OS_LINUX OR OS_FREEBSD OR OS_OPENBSD)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(
    FFMPEG
    REQUIRED
    IMPORTED_TARGET
    libavformat
    libavcodec
    libavutil
    libswresample
    libswscale
  )
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE PkgConfig::FFMPEG)
else()
  find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h REQUIRED)
  target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${FFMPEG_INCLUDE_DIR})
  foreach(_lib IN LISTS _reelflow_ffmpeg_libs)
    find_library(FFMPEG_${_lib}_LIBRARY NAMES ${_lib} lib${_lib} REQUIRED)
    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${FFMPEG_${_lib}_LIBRARY})
  endforeach()
  if(OS_WINDOWS)
    # Ship the FFmpeg DLLs we were built against next to the plugin; OBS
    # loads plugins with their own folder on the DLL search path.
    get_filename_component(_ffmpeg_root "${FFMPEG_INCLUDE_DIR}" DIRECTORY)
    file(
      GLOB _ffmpeg_dlls
      "${_ffmpeg_root}/bin/avformat-*.dll"
      "${_ffmpeg_root}/bin/avcodec-*.dll"
      "${_ffmpeg_root}/bin/avutil-*.dll"
      "${_ffmpeg_root}/bin/swresample-*.dll"
      "${_ffmpeg_root}/bin/swscale-*.dll"
    )
    install(FILES ${_ffmpeg_dlls} DESTINATION ${CMAKE_PROJECT_NAME}/bin/64bit COMPONENT Runtime)
  endif()
endif()

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    src/plugin-main.c
    src/reelflow-source.c
    src/reelflow-clip.c
    src/reelflow-dock.cpp
    src/reelflow-editor.cpp
    src/reelflow-media.cpp
)

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})
