# Tool 3 of the Metal renderer plan: ahead-of-time Xenos shader -> Metal Shading Language batch.
#
# Built INSIDE the ReXGlue SDK tree (pinned ebac1cf): the private workflow adds this folder with
#   add_subdirectory(<this folder> ${CMAKE_BINARY_DIR}/nfsmw_shader_batch)
# right after the SDK's own targets, so rexgpu-xenos-base, rexfilesystem-objects and glslang exist.
# It reuses ReXGlue's Xenos -> SPIR-V shader translator (the one the iPad build runs today) and
# SPIRV-Cross for SPIR-V -> MSL. No game data is part of this tool.

# The SDK turns every warning into an error; third-party code and this tool only report them.
add_compile_options(-Wno-error)

include(FetchContent)
set(SPIRV_CROSS_CLI OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_CPP OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_REFLECT OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_C_API OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_UTIL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_GLSL ON CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_MSL ON CACHE BOOL "" FORCE)
set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
FetchContent_Declare(
  nfsmw_spirv_cross
  GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Cross.git
  GIT_TAG vulkan-sdk-1.3.296.0
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(nfsmw_spirv_cross)
foreach (t spirv-cross-core spirv-cross-glsl spirv-cross-msl)
  if (TARGET ${t})
    target_compile_options(${t} PRIVATE -w)
  endif ()
endforeach ()

set(NFSMW_XENOS_SPIRV_SOURCES
    ${REXGLUE_ROOT}/src/gpu/xenos/pipeline/shader/spirv_builder.cpp
    ${REXGLUE_ROOT}/src/gpu/xenos/pipeline/shader/spirv.cpp
    ${REXGLUE_ROOT}/src/gpu/xenos/pipeline/shader/spirv_translator.cpp
    ${REXGLUE_ROOT}/src/gpu/xenos/pipeline/shader/spirv_translator_alu.cpp
    ${REXGLUE_ROOT}/src/gpu/xenos/pipeline/shader/spirv_translator_fetch.cpp
    ${REXGLUE_ROOT}/src/gpu/xenos/pipeline/shader/spirv_translator_memexport.cpp
    ${REXGLUE_ROOT}/src/gpu/xenos/pipeline/shader/spirv_translator_rb.cpp
)

add_executable(nfsmw_shader_batch shader_batch.cpp ${NFSMW_XENOS_SPIRV_SOURCES}
                                  $<TARGET_OBJECTS:rexfilesystem-objects>)
if (COMMAND rexglue_link_host_allocator)
  rexglue_link_host_allocator(nfsmw_shader_batch)
endif ()
# Same as the SDK's Vulkan GPU library, which compiles these translator sources today.
target_compile_definitions(nfsmw_shader_batch PRIVATE REX_GPU_XENOS_STATIC)
target_include_directories(
  nfsmw_shader_batch PRIVATE ${REXGLUE_ROOT}/src ${PROJECT_BINARY_DIR}/include
                             ${REXGLUE_ROOT}/thirdparty/renderdoc ${REXGLUE_ROOT}
                             ${REXGLUE_ROOT}/thirdparty
)
target_link_libraries(
  nfsmw_shader_batch
  PRIVATE rexgpu-xenos-base
          rexgpu
          rexbase
          rexxenos
          renderdoc
          xxHash::xxhash
          glslang::SPIRV
          glslang
          MachineIndependent
          GenericCodeGen
          OSDependent
          OGLCompiler
          Vulkan::Headers
          excrypt
          mspack
          spirv-cross-msl
          spirv-cross-glsl
          spirv-cross-core
)
