cmake_minimum_required(VERSION 3.21)
project(konos LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui Widgets Svg OpenGLWidgets DBus Network Test)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBVLC REQUIRED IMPORTED_TARGET libvlc)
pkg_check_modules(VLC_PLUGIN REQUIRED vlc-plugin)
pkg_check_modules(TAGLIB REQUIRED IMPORTED_TARGET taglib)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavfilter libavutil libswresample libswscale)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(LIBPULSE QUIET IMPORTED_TARGET libpulse)
pkg_check_modules(PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(CMAKE_CXX_VISIBILITY_PRESET hidden)
  set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
endif()

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB konos_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM konos_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(konos_core STATIC ${konos_sources})
target_include_directories(konos_core PUBLIC src)
# Only vlcvars.cpp needs VLC's internal plugin headers (without -D__PLUGIN__ or -I/usr/include).
list(REMOVE_ITEM VLC_PLUGIN_INCLUDE_DIRS /usr/include)
set_source_files_properties(src/vlcvars.cpp PROPERTIES INCLUDE_DIRECTORIES "${VLC_PLUGIN_INCLUDE_DIRS}")
target_compile_definitions(konos_core PUBLIC KONOS_OMARCHY QT_USE_QSTRINGBUILDER)
if(DEFINED ENV{OPENSUBTITLES_API_KEY} AND NOT "$ENV{OPENSUBTITLES_API_KEY}" STREQUAL "")
  target_compile_definitions(konos_core PRIVATE KONOS_OPENSUBTITLES_KEY="$ENV{OPENSUBTITLES_API_KEY}")
endif()
target_link_libraries(konos_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Svg Qt6::OpenGLWidgets Qt6::DBus Qt6::Network
  PkgConfig::LIBVLC PkgConfig::TAGLIB PkgConfig::FFMPEG PkgConfig::SQLITE3 ${VLC_PLUGIN_LINK_LIBRARIES})
if(LIBPULSE_FOUND)
  target_compile_definitions(konos_core PUBLIC KONOS_HAS_PULSE)
  target_link_libraries(konos_core PUBLIC PkgConfig::LIBPULSE)
endif()
if(PIPEWIRE_FOUND)
  target_compile_definitions(konos_core PUBLIC KONOS_HAS_PIPEWIRE)
  target_link_libraries(konos_core PUBLIC PkgConfig::PIPEWIRE)
endif()
target_compile_options(konos_core PUBLIC -Wall -Wextra)

set(konos_ipo_ok FALSE)
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  target_compile_options(konos_core PUBLIC -ffunction-sections -fdata-sections -fstack-protector-strong)
  target_link_options(konos_core PUBLIC -Wl,--gc-sections -Wl,--as-needed -Wl,-z,relro,-z,now)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT konos_ipo_ok)
endif()

add_executable(konos src/main.cpp src/resources.qrc)
target_link_libraries(konos PRIVATE konos_core)
if(konos_ipo_ok)
  set_property(TARGET konos_core konos PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

enable_testing()
add_executable(konos_tests tests/konos_tests.cpp src/resources.qrc)
target_link_libraries(konos_tests PRIVATE konos_core Qt6::Test)
add_test(NAME konos_tests COMMAND konos_tests)
set_tests_properties(konos_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS konos RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES share/konos.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/konos.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE resources/fonts/Inter-LICENSE.txt DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/konos)
