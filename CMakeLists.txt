cmake_minimum_required(VERSION 3.16)
project(image_viewer CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)
pkg_check_modules(WEBP REQUIRED IMPORTED_TARGET libwebp)
pkg_check_modules(HEIF REQUIRED IMPORTED_TARGET libheif)

# ウィンドウアイコンを実行ファイルに埋め込み、インストール先に依存せず表示できるようにする
set(ICON_PNG ${CMAKE_CURRENT_SOURCE_DIR}/assets/iv.png)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${ICON_PNG})
file(READ ${ICON_PNG} ICON_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," ICON_BYTES "${ICON_HEX}")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/icon_data.cpp
  "#include <cstddef>\n#include <cstdint>\n"
  "extern const uint8_t kIconPng[] = {${ICON_BYTES}};\n"
  "extern const size_t kIconPngSize = sizeof(kIconPng);\n")

add_executable(iv
  src/main.cpp
  src/thumbnail.cpp
  src/decoder.cpp
  src/file_list.cpp
  src/image_cache.cpp
  src/scale_overlay.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/icon_data.cpp
)
target_compile_options(iv PRIVATE -Wall -Wextra)
target_link_libraries(iv PRIVATE
  PkgConfig::SDL2 PkgConfig::JPEG PkgConfig::PNG PkgConfig::WEBP PkgConfig::HEIF Threads::Threads)
