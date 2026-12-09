# SPDX-License-Identifier: GPL-3.0-or-later
# Q3: the D3D12 bridge (FSR 3.1, XeSS) on this machine's GPU, without a game.
add_executable(upscale12_test main.cpp ${PROJECT_SOURCE_DIR}/src/dll/upscale12.cpp ${PROJECT_SOURCE_DIR}/src/dll/upscale_vk.cpp
  ${PROJECT_SOURCE_DIR}/src/dll/ngx.cpp ${PROJECT_SOURCE_DIR}/src/dll/config.cpp ${PROJECT_SOURCE_DIR}/src/dll/log.cpp)
target_include_directories(upscale12_test PRIVATE ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src/dll)
target_link_libraries(upscale12_test PRIVATE d3d11 dxgi)
