# JVM-free shared rendering core for Radiante Hybrid and RenderLab.
# Must never link JNI, Minecraft, windowing, or swapchain libraries.

find_program(HYBRID_GLSLANG_VALIDATOR
    NAMES glslangValidator glslangValidator.exe
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin"
    REQUIRED
)

set(HYBRID_SHADER_SRC_DIR "${PROJECT_SOURCE_DIR}/src/shader/world/hybrid")
set(HYBRID_SHADER_OUT_DIR "${CMAKE_BINARY_DIR}/hybrid_shaders/world/hybrid")
file(MAKE_DIRECTORY "${HYBRID_SHADER_OUT_DIR}")

file(GLOB HYBRID_SHADER_COMMON_DEPS CONFIGURE_DEPENDS "${HYBRID_SHADER_SRC_DIR}/common/*.glsl")

set(HYBRID_SHADER_SOURCES
    "${HYBRID_SHADER_SRC_DIR}/m1a_triangle.vert"
    "${HYBRID_SHADER_SRC_DIR}/m1a_triangle.frag"
    "${HYBRID_SHADER_SRC_DIR}/m1b_gbuffer.vert"
    "${HYBRID_SHADER_SRC_DIR}/m1b_gbuffer.frag"
    "${HYBRID_SHADER_SRC_DIR}/m1b_sun_shadow.comp"
    "${HYBRID_SHADER_SRC_DIR}/m1c_gbuffer.vert"
    "${HYBRID_SHADER_SRC_DIR}/m1c_gbuffer.frag"
    "${HYBRID_SHADER_SRC_DIR}/m1c_sun_shadow.comp"
    "${HYBRID_SHADER_SRC_DIR}/replay_local_game.comp"
    "${HYBRID_SHADER_SRC_DIR}/replay_local_reference.comp"
    "${HYBRID_SHADER_SRC_DIR}/replay_vis_cache_commit.comp"
    "${HYBRID_SHADER_SRC_DIR}/replay_ddgi_update.comp"
    "${HYBRID_SHADER_SRC_DIR}/replay_ddgi_resolve.comp"
    "${HYBRID_SHADER_SRC_DIR}/hybrid_cluster_mark.comp"
    "${HYBRID_SHADER_SRC_DIR}/hybrid_light_cluster.comp"
)

set(HYBRID_SHADER_OUTPUTS "")
foreach(HYBRID_SHADER ${HYBRID_SHADER_SOURCES})
    get_filename_component(SHADER_NAME "${HYBRID_SHADER}" NAME_WE)
    get_filename_component(SHADER_EXT "${HYBRID_SHADER}" LAST_EXT)
    string(REPLACE "." "" SHADER_STAGE "${SHADER_EXT}")
    set(SPV_OUT "${HYBRID_SHADER_OUT_DIR}/${SHADER_NAME}_${SHADER_STAGE}.spv")
    add_custom_command(
        OUTPUT "${SPV_OUT}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${HYBRID_SHADER_OUT_DIR}"
        COMMAND "${HYBRID_GLSLANG_VALIDATOR}" -V "${HYBRID_SHADER}" -o "${SPV_OUT}" --target-env vulkan1.4 -I${PROJECT_SOURCE_DIR}/src -I${PROJECT_SOURCE_DIR}/src/shader
        DEPENDS "${HYBRID_SHADER}" ${HYBRID_SHADER_COMMON_DEPS}
        COMMENT "Compiling hybrid shader ${SHADER_NAME}${SHADER_EXT} -> ${SHADER_NAME}_${SHADER_STAGE}.spv"
        VERBATIM
    )
    list(APPEND HYBRID_SHADER_OUTPUTS "${SPV_OUT}")
endforeach()

add_custom_target(hybrid_shaders DEPENDS ${HYBRID_SHADER_OUTPUTS})

set(HYBRID_CORE_SOURCES
    metrics.cpp
    image_io.cpp
    vulkan_doctor.cpp
    offscreen_renderer.cpp
    procedural_scene.cpp
    compare.cpp
    m1b_renderer.cpp
    rlscene.cpp
    replay_renderer.cpp
)

add_library(hybrid_core STATIC ${HYBRID_CORE_SOURCES})

target_include_directories(hybrid_core
    PUBLIC
        "${PROJECT_SOURCE_DIR}/src"
        "${VOLK_INCLUDE_DIR}"
        "${VMA_INCLUDE_DIR}"
        "${GLM_INCLUDE_DIR}"
    PRIVATE
        "${STB_INCLUDE_DIR}"
)

target_link_libraries(hybrid_core
    PUBLIC
        volk::volk
        VulkanMemoryAllocator
        nlohmann_json::nlohmann_json
)

target_compile_definitions(hybrid_core
    PUBLIC
        VK_NO_PROTOTYPES
)

if(MSVC)
    target_compile_definitions(hybrid_core PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
    target_compile_options(hybrid_core PRIVATE /utf-8 /W3)
else()
    set_target_properties(hybrid_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

set(HYBRID_SHADER_OUTPUT_DIR "${HYBRID_SHADER_OUT_DIR}" CACHE INTERNAL "Compiled hybrid SPIR-V output directory")
set(HYBRID_SHADER_OUTPUT_FILES "${HYBRID_SHADER_OUTPUTS}" CACHE INTERNAL "Compiled hybrid SPIR-V files")
