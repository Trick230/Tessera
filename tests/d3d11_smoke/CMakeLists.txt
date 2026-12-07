# SPDX-License-Identifier: GPL-3.0-or-later
# Runs a tiny D3D11 app with the layer next to it as d3d11.dll (app-folder
# DLLs win over System32 for d3d11, which is not a KnownDLL).
add_executable(d3d11_smoke main.cpp upload_flight.cpp limiter_bench.cpp first_use.cpp)
target_include_directories(d3d11_smoke PRIVATE ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src/dll)
target_link_libraries(d3d11_smoke PRIVATE d3d11 d3d12 dxgi d3dcompiler)
target_compile_options(d3d11_smoke PRIVATE /EHsc)
# Layer copies next to the app. Custom commands that depend on the layer files,
# so a layer-only change is copied too (a POST_BUILD step ran only when
# d3d11_smoke itself relinked, leaving the tests on the previous layer).
set(smoke_layers)
foreach(pair tessera_d3d11=d3d11.dll tessera_dxgi=tessera_dxgi.dll tessera_vulkan=tessera_vulkan.dll
             tessera_vklayer=tessera_vklayer.dll)
  string(REPLACE "=" ";" pair ${pair})
  list(GET pair 0 layer)
  list(GET pair 1 name)
  add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${name}
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${layer}> ${CMAKE_CURRENT_BINARY_DIR}/${name}
    DEPENDS ${layer} VERBATIM)
  list(APPEND smoke_layers ${CMAKE_CURRENT_BINARY_DIR}/${name})
endforeach()
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/tessera_vklayer.json
  COMMAND ${CMAKE_COMMAND} -E copy ${PROJECT_SOURCE_DIR}/src/dll/tessera_vklayer.json ${CMAKE_CURRENT_BINARY_DIR}/tessera_vklayer.json
  DEPENDS ${PROJECT_SOURCE_DIR}/src/dll/tessera_vklayer.json VERBATIM)
list(APPEND smoke_layers ${CMAKE_CURRENT_BINARY_DIR}/tessera_vklayer.json)
add_custom_target(d3d11_smoke_layers ALL DEPENDS ${smoke_layers})
add_dependencies(d3d11_smoke d3d11_smoke_layers)
add_library(nvapi_probe SHARED nvapi_probe.cpp)
target_link_libraries(nvapi_probe PRIVATE dxgi)
add_dependencies(d3d11_smoke nvapi_probe)
add_library(load_probe SHARED load_probe.cpp)
add_dependencies(d3d11_smoke load_probe)
