# port/wasm/port_wasm.cmake -- the wasm32 build's changes to the target graph.
# Included from port/CMakeLists.txt, just before port_overlay_finish(), when PORT_WASM
# (set by port/wasm/toolchain.cmake). See port/wasm/README.md.
#
# Files whose whole job is a Windows device are swapped for wasm versions:
#   hal/gpu_device.cpp hal/gpu_present.cpp     Direct3D 11 device and present path,
#   hal/gpu_raster.cpp hal/presenter.cpp       GPU renderer, presenter thread
#                                              -> wasm/host/gpu_stubs.cpp (all "off";
#                                                 the CPU raster in ntr/gx.cpp draws)
#   hal/pmf_tc.cpp                             x86 thiscall stubs written at run time
#                                              -> wasm/host/pmf_tc_wasm.cpp (identity)
#   hal/pad_backend.cpp                        XInput / DirectInput
#                                              -> wasm/host/pad_wasm.cpp (host pad)
# Everything else Win32 compiles against port/wasm/include/windows.h, implemented by
# wasm/host/win32_shim.cpp.

set(_pw_dir "${CMAKE_CURRENT_SOURCE_DIR}/wasm")
foreach(_pw_f hal/gpu_device.cpp hal/gpu_present.cpp hal/gpu_raster.cpp hal/presenter.cpp
              hal/pmf_tc.cpp hal/pad_backend.cpp)
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/${_pw_f}" PROPERTIES HEADER_FILE_ONLY TRUE)
endforeach()
set(PORT_WASM_HOST_SOURCES
    "${_pw_dir}/host/gpu_stubs.cpp"
    "${_pw_dir}/host/pmf_tc_wasm.cpp"
    "${_pw_dir}/host/pad_wasm.cpp"
    "${_pw_dir}/host/win32_shim.cpp"
    "${_pw_dir}/host/gpu_host.cpp"
    "${_pw_dir}/host/game_heap_wasm.cpp")
foreach(_pw_t IN ITEMS walk_window)
    if(TARGET ${_pw_t})
        target_sources(${_pw_t} PRIVATE ${PORT_WASM_HOST_SOURCES})
        target_include_directories(${_pw_t} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
endforeach()
# The PS3's module: picture buffers for RenderScale 2 at most (ntr/ppu.h)
option(PORT_WASM_SMALL_TIER "picture buffers of 684x384 instead of 1368x768" OFF)
if(PORT_WASM_SMALL_TIER)
    add_compile_definitions(PORT_WASM_SMALL_TIER)
endif()
message(STATUS "PORT_WASM: Windows device files swapped for port/wasm/host replacements")
