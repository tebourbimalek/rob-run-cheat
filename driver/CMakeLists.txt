# Driver tool — manual-map loader.
# Windows-only. Build via MSVC:
#   cmake -S driver -B driver\build -G "Visual Studio 17 2022" -A x64
#   cmake --build driver\build --config Release
cmake_minimum_required(VERSION 3.20)
project(robcheat_mapper LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)

if(MSVC)
  add_compile_options(/W3)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# --- legacy scaffold loader (unchanged role, WIN32 GUI) ----------------------
add_executable(mapper_main WIN32
    mapper.cpp
    vuln_driver.cpp
)
target_include_directories(mapper_main PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mapper_main PRIVATE Shlwapi)
if(MSVC)
  set_property(TARGET mapper_main PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
endif()
set_target_properties(mapper_main PROPERTIES OUTPUT_NAME "mapper_main"
                      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# --- Phase 1: rb_map.exe — real manual mapper (console, static CRT) ----------
add_executable(rb_map rb_map.cpp)
target_include_directories(rb_map PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(rb_map PRIVATE cxx_std_20)
if(MSVC)
  set_property(TARGET rb_map PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
target_link_libraries(rb_map PRIVATE shell32)

# --- optional end-to-end selftest (mapper into a throwaway process) ----------
option(RB_SELFTEST "Build the mapper selftest host + payload" OFF)
if(RB_SELFTEST)
  add_library(test_payload SHARED selftest/payload.cpp)
  if(MSVC)
    target_compile_options(test_payload PRIVATE /GS- /Oi-)
    target_link_options(test_payload PRIVATE /NODEFAULTLIB /ENTRY:DllMain)
  endif()

  add_executable(test_host selftest/host.cpp)
  if(MSVC)
    set_property(TARGET test_host PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
  endif()

  # Two ordered TLS callbacks + DllMain (CRT static so a TLS dir exists).
  add_library(payload_tls SHARED selftest/payload_tls.cpp)
  # Throw/catch across a mapped frame (needs .pdata registration).
  add_library(payload_seh SHARED selftest/payload_seh.cpp)
  foreach(t payload_tls payload_seh)
    if(MSVC)
      target_compile_options(${t} PRIVATE /EHsc)
      target_link_options(${t} PRIVATE "/INCLUDE:_tls_used")
      set_property(TARGET ${t} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
  endforeach()
endif()
