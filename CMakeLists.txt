cmake_minimum_required(VERSION 3.20)
project(lego_marvel_super_heroes_mp LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "This mod targets the Windows Steam build.")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "Configure with the Win32/x86 generator: the game executable is 32-bit.")
endif()

add_library(marvel_mp_core STATIC
  src/runtime/mp_net.cpp
  src/runtime/input_bridge.cpp
  src/runtime/player_state.cpp
  src/runtime/multiplayer.cpp
  src/runtime/marvel_adapter.cpp
  src/runtime/frame_hook.cpp
  src/runtime/overlay.cpp
  src/runtime/steam_save_hook.cpp
)
target_include_directories(marvel_mp_core PUBLIC src)
target_compile_features(marvel_mp_core PUBLIC cxx_std_17)
target_compile_definitions(marvel_mp_core PRIVATE NOMINMAX)
target_link_libraries(marvel_mp_core PUBLIC ws2_32 winhttp iphlpapi advapi32 d3d9 user32 dxguid)

if(MSVC)
  target_compile_options(marvel_mp_core PRIVATE /W4 /permissive- /EHsc)
  set_property(TARGET marvel_mp_core PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_library(marvel_mp SHARED src/plugin/plugin.cpp)
target_link_libraries(marvel_mp PRIVATE marvel_mp_core)
target_include_directories(marvel_mp PRIVATE src)
target_compile_features(marvel_mp PRIVATE cxx_std_17)
set_target_properties(marvel_mp PROPERTIES PREFIX "" OUTPUT_NAME "marvel_mp")

add_executable(marvel_mp_launcher WIN32 src/launcher/launcher.cpp)
target_compile_features(marvel_mp_launcher PRIVATE cxx_std_17)
target_link_libraries(marvel_mp_launcher PRIVATE shell32 user32 comctl32 gdi32 winhttp advapi32)
if(MSVC)
  target_compile_options(marvel_mp PRIVATE /W4 /permissive- /EHsc)
  target_compile_options(marvel_mp_launcher PRIVATE /W4 /permissive- /EHsc)
  set_property(TARGET marvel_mp PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  set_property(TARGET marvel_mp_launcher PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
