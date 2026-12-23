cmake_minimum_required(VERSION 3.20)
project(strinova_dma CXX)
set(CMAKE_CXX_STANDARD 17)

# ---- パスは環境に合わせて変更 ----
set(IMGUI_DIR "C:/Users/Nyan/Desktop/新しいフォルダー/imgui-1.90.5")
set(VMM_DIR   "${CMAKE_SOURCE_DIR}/memprocfs")   # vmmdll.h / vmm.lib / vmm.dll

add_executable(strinova_dma
    src/main.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
)

target_include_directories(strinova_dma PRIVATE
    src
    ${IMGUI_DIR}
    ${IMGUI_DIR}/backends
    ${VMM_DIR}
)

target_link_directories(strinova_dma PRIVATE ${VMM_DIR})
target_link_libraries(strinova_dma PRIVATE vmm leechcore d3d11 dxgi d3dcompiler dwmapi)

# ---- ツール ----
add_executable(verify_offsets tools/verify_offsets.cpp)
target_include_directories(verify_offsets PRIVATE ${VMM_DIR})
target_link_directories(verify_offsets PRIVATE ${VMM_DIR})
target_link_libraries(verify_offsets PRIVATE vmm leechcore)

add_executable(dump_proc tools/dump_proc.cpp)
target_include_directories(dump_proc PRIVATE ${VMM_DIR})
target_link_directories(dump_proc PRIVATE ${VMM_DIR})
target_link_libraries(dump_proc PRIVATE vmm leechcore)

add_executable(extract_all tools/extract_all.cpp)
target_include_directories(extract_all PRIVATE ${VMM_DIR})
target_link_directories(extract_all PRIVATE ${VMM_DIR})
target_link_libraries(extract_all PRIVATE vmm leechcore)

# vmm.dll / leechcore.dll / FTD3XX.dll / FTD3XXWU.dll を
# 出力exeと同じフォルダにコピーすること (memprocfs/ にある)
