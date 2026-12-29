cmake_minimum_required(VERSION 3.20)
project(mohaavr C CXX)

# Medal of Honor: Allied Assault VR: opengl32.dll that goes next to MOHAA.exe.
# The game is 32-bit, so the dll is too: configure with  -A Win32
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "build it 32-bit: cmake -S . -B build -A Win32")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # no runtime DLLs to ship
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
# Allied Assault and Spearhead: Breakthrough is not supported (no VR there, the game runs as usual)
add_compile_definitions(PCVR_NO_BREAKTHROUGH)

# pcvr_core: Direct3D 9 hooks, stereo rendering, OpenXR, the MOHAA module (src/game)
add_library(pcvr_core STATIC
  src/core/config.cpp
  src/core/log.cpp
  src/core/vtable.cpp
  src/core/d3d9_vtbl.c
  src/core/d3d9_hooks.cpp
  src/core/capture.cpp
  src/core/imagefile.cpp
  src/core/iat.cpp
  src/core/compat.cpp
  src/core/dinput_hooks.cpp
  src/core/autotest.cpp
  src/core/postfx.cpp
  src/core/crash.cpp
  src/vr/stereo.cpp
  src/vr/preview.cpp
  src/vr/xr.cpp
  src/game/game.cpp
  src/game/pk3.cpp
)
target_include_directories(pcvr_core PUBLIC src/core PRIVATE third_party/openxr/include)
target_link_libraries(pcvr_core PUBLIC advapi32 user32 d3d11 dxgi dxguid)
target_compile_options(pcvr_core PRIVATE /W3)

# opengl32.dll: OpenGL 1.x -> Direct3D 9 with QindieGL (third_party/QindieGL, GPLv3, changed where marked "PCVR:")
# + pcvr_core. D3DX and dxerr are replaced by src/proxy_opengl/compat.
file(GLOB QINDIEGL_SRC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/QindieGL/code/*.cpp)
add_library(proxy_opengl SHARED
  ${QINDIEGL_SRC}
  src/proxy_opengl/opengl_entry.cpp
  src/proxy_opengl/opengl32.def
)
set_target_properties(proxy_opengl PROPERTIES OUTPUT_NAME opengl32 PREFIX ""
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
  RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin
  RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/bin
  RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_BINARY_DIR}/bin)
target_include_directories(proxy_opengl BEFORE PRIVATE src/proxy_opengl/compat third_party/QindieGL/code)
target_compile_options(proxy_opengl PRIVATE /UUNICODE /U_UNICODE /W1 /wd4996)
target_link_libraries(proxy_opengl PRIVATE pcvr_core)

# the 32-bit OpenXR loader goes next to the dll
add_custom_command(TARGET proxy_opengl POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/third_party/openxr/Win32/openxr_loader.dll ${CMAKE_BINARY_DIR}/bin/)
