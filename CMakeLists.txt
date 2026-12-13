cmake_minimum_required(VERSION 3.16)
project(RoverVision VERSION 0.1.0 LANGUAGES C CXX)

include(ExternalProject)
find_package(Threads REQUIRED)
find_program(FFMPEG_MAKE NAMES make)
if(NOT FFMPEG_MAKE)
    message(FATAL_ERROR "GNU Make is required to build the vendored FFmpeg")
endif()

set(ROVERVISION_FFMPEG_JOBS 4 CACHE STRING "Parallel jobs for the vendored FFmpeg build")

set(FFMPEG_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg")
set(FFMPEG_BUILD "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg")
if(NOT EXISTS "${FFMPEG_SOURCE}/configure")
    message(FATAL_ERROR "Initialize vendored FFmpeg with git submodule update --init third_party/ffmpeg")
endif()

set(FFMPEG_LIBRARIES)
foreach(component avdevice avformat avcodec swscale avutil)
    list(APPEND FFMPEG_LIBRARIES "${FFMPEG_BUILD}/lib${component}/lib${component}.a")
endforeach()

# Keep generated files in the build tree and use FFmpeg's own build system.
ExternalProject_Add(vendored_ffmpeg
    SOURCE_DIR "${FFMPEG_SOURCE}"
    BINARY_DIR "${FFMPEG_BUILD}"
    CONFIGURE_COMMAND "${FFMPEG_SOURCE}/configure"
        "--cc=${CMAKE_C_COMPILER}"
        --disable-autodetect --disable-programs --disable-doc --disable-network
        --disable-shared --enable-static --disable-x86asm
        --disable-avfilter --disable-swresample
        --disable-everything --enable-indev=v4l2
        --enable-decoder=rawvideo,mjpeg,h264,mpeg4,cpia
        --enable-parser=h264,mpeg4video
    BUILD_COMMAND "${FFMPEG_MAKE}" -j${ROVERVISION_FFMPEG_JOBS}
    BUILD_ALWAYS TRUE
    BUILD_BYPRODUCTS ${FFMPEG_LIBRARIES}
    INSTALL_COMMAND ""
)

find_package(X11 REQUIRED)
find_package(ALSA REQUIRED)
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/opus/CMakeLists.txt")
    message(FATAL_ERROR "Initialize vendored Opus with git submodule update --init third_party/opus")
endif()

function(add_vendored_opus)
    # Keep the static library setting local to Opus.
    set(BUILD_SHARED_LIBS OFF)
    set(OPUS_BUILD_SHARED_LIBRARY OFF)
    add_subdirectory(third_party/opus EXCLUDE_FROM_ALL)
endfunction()
add_vendored_opus()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GPIOD REQUIRED IMPORTED_TARGET libgpiodcxx>=2.0)

find_path(VPX_INCLUDE_DIR vpx/vpx_encoder.h)
find_library(VPX_LIBRARY vpx)
find_path(MICROHTTPD_INCLUDE_DIR microhttpd.h)
find_library(MICROHTTPD_LIBRARY microhttpd)
if(NOT VPX_INCLUDE_DIR OR NOT VPX_LIBRARY OR NOT MICROHTTPD_INCLUDE_DIR OR NOT MICROHTTPD_LIBRARY)
    message(FATAL_ERROR "WebRTC streaming requires libvpx-dev and libmicrohttpd-dev")
endif()

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libdatachannel/deps/libjuice/CMakeLists.txt")
    message(FATAL_ERROR "Initialize WebRTC dependencies with git submodule update --init --recursive third_party/libdatachannel")
endif()
set(NO_EXAMPLES ON)
set(NO_TESTS ON)
set(NO_WEBSOCKET ON)
add_subdirectory(third_party/libdatachannel EXCLUDE_FROM_ALL)

add_executable(rovervision-preview
    src/audio_capture.cpp
    src/live_preview.cpp
    src/capture.cpp
    src/preview_window.cpp
    src/stream.cpp
    src/webrtc_server.cpp
)
target_include_directories(rovervision-preview PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
add_dependencies(rovervision-preview vendored_ffmpeg)
target_include_directories(rovervision-preview SYSTEM PRIVATE "${FFMPEG_BUILD}" "${FFMPEG_SOURCE}" "${VPX_INCLUDE_DIR}" "${MICROHTTPD_INCLUDE_DIR}")
target_link_libraries(rovervision-preview PRIVATE
    ${FFMPEG_LIBRARIES} LibDataChannel::LibDataChannelStatic
    ${VPX_LIBRARY} ${MICROHTTPD_LIBRARY} PkgConfig::GPIOD
    Opus::opus ALSA::ALSA X11::X11 Threads::Threads ${CMAKE_DL_LIBS} m)
target_compile_features(rovervision-preview PRIVATE cxx_std_17)
set_target_properties(rovervision-preview PROPERTIES CXX_EXTENSIONS OFF)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(rovervision-preview PRIVATE -Wall -Wextra -Wpedantic)
endif()

install(TARGETS rovervision-preview RUNTIME DESTINATION bin COMPONENT preview)
install(FILES third_party/opus/COPYING DESTINATION share/doc/rovervision-preview
        RENAME opus-copyright COMPONENT preview)

set(CPACK_PACKAGE_NAME "rovervision-preview")
set(CPACK_PACKAGE_CONTACT "RoverVision maintainers")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Linux video capture, X11 preview, and WebRTC streaming")
set(CPACK_GENERATOR "DEB")
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
# Package only RoverVision's executable and derive runtime dependencies from it.
set(CPACK_INSTALL_CMAKE_PROJECTS "${CMAKE_BINARY_DIR};RoverVision;preview;/")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION "video")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
include(CPack)
