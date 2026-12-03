# SPDX-License-Identifier: GPL-3.0-or-later
# tessera_warm.exe (S5): out-of-process shader warm-up, run by the app before
# the game. Separate exe so a driver crash never takes the app down.
add_executable(tessera_warm main.cpp)
target_include_directories(tessera_warm PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(tessera_warm PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(tessera_warm PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc>)
target_link_libraries(tessera_warm PRIVATE d3d11 d3d12 dxgi d3dcompiler dxguid)

add_executable(warm_geometry_smoke EXCLUDE_FROM_ALL ../../tests/warm_geometry.cpp)
target_include_directories(warm_geometry_smoke PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(warm_geometry_smoke PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(warm_geometry_smoke PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc>)
target_link_libraries(warm_geometry_smoke PRIVATE d3d11 d3d12 dxgi d3dcompiler dxguid)

# D3D12 pipeline build from a scanned store on WARP (tests/run_smoke.ps1).
add_executable(warm_d3d12_smoke ../../tests/warm_d3d12.cpp)
target_include_directories(warm_d3d12_smoke PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(warm_d3d12_smoke PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(warm_d3d12_smoke PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc>)
target_link_libraries(warm_d3d12_smoke PRIVATE d3d11 d3d12 dxgi d3dcompiler dxguid)
# The toolchain's WARP (tools/toolchain.ps1), in WARP\ next to the test: the test
# loads it by full path for mesh shaders on GPU-less machines.
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(_warp_arch x64)
else()
  set(_warp_arch x86)
endif()
file(GLOB _warp_dll "${PROJECT_SOURCE_DIR}/.toolchain/windows-*/warp/${_warp_arch}/d3d10warp.dll")
if(_warp_dll)
  list(GET _warp_dll 0 _warp_dll)
  add_custom_command(TARGET warm_d3d12_smoke POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:warm_d3d12_smoke>/WARP
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_warp_dll} $<TARGET_FILE_DIR:warm_d3d12_smoke>/WARP/d3d10warp.dll)
endif()
