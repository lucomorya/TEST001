cmake_minimum_required(VERSION 3.15)
project(stitch LANGUAGES C CXX)

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# ---- command-line tool: plain C99, needs nothing but the C library ----
add_executable(stitch stitch.c)
if(UNIX)
  target_link_libraries(stitch PRIVATE m)
endif()
if(WIN32)
  target_link_libraries(stitch PRIVATE shell32)        # CommandLineToArgvW (UTF-8 file names)
endif()
if(MSVC)
  # link the C runtime statically: stitch.exe then runs on a clean Windows install
  set_property(TARGET stitch PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(MINGW)
  target_link_options(stitch PRIVATE -static)          # no libgcc/winpthread DLLs needed
endif()

# ---- GUI (optional): Qt 6 or Qt 5 Widgets, built next to `stitch` so it finds it ----
find_package(QT NAMES Qt6 Qt5 COMPONENTS Widgets)
if(QT_FOUND)
  find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Widgets)
  add_executable(stitch-gui stitch_gui.cpp)
  target_link_libraries(stitch-gui PRIVATE Qt${QT_VERSION_MAJOR}::Widgets)
  set_target_properties(stitch-gui PROPERTIES WIN32_EXECUTABLE ON)   # no console window
else()
  message(WARNING "Qt Widgets not found - building only the command-line tool.")
endif()
