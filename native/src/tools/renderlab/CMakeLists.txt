# Standalone RenderLab offscreen CLI host and hybrid_core L0 CPU tests.
# Zero JVM, JNI, Minecraft, windowing, or swapchain dependencies.

if(PRISM_BUILD_PRISM)
    set(RENDERLAB_EXCLUDE_FLAG EXCLUDE_FROM_ALL)
else()
    set(RENDERLAB_EXCLUDE_FLAG "")
endif()

add_executable(renderlab ${RENDERLAB_EXCLUDE_FLAG}
    main.cpp
    vma_impl.cpp
)
add_dependencies(renderlab hybrid_shaders)
target_link_libraries(renderlab PRIVATE hybrid_core nlohmann_json::nlohmann_json)
if(MSVC)
    target_compile_definitions(renderlab PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(renderlab PRIVATE /utf-8 /W3)
endif()

# Stage compiled hybrid SPIR-V shaders right beside renderlab.exe so the binary is portable out-of-the-box.
add_custom_command(TARGET renderlab POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:renderlab>/shaders/world/hybrid"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${HYBRID_SHADER_OUTPUT_DIR}"
        "$<TARGET_FILE_DIR:renderlab>/shaders/world/hybrid"
    COMMENT "Staging hybrid SPIR-V shaders next to renderlab"
)

add_executable(hybrid_core_tests ${RENDERLAB_EXCLUDE_FLAG}
    hybrid_core_tests.cpp
    vma_impl.cpp
)
target_link_libraries(hybrid_core_tests PRIVATE hybrid_core nlohmann_json::nlohmann_json)
if(MSVC)
    target_compile_definitions(hybrid_core_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(hybrid_core_tests PRIVATE /utf-8 /W3)
endif()

add_test(NAME hybrid_core_tests COMMAND hybrid_core_tests)

# Keep upstream native_tests in sync when building the full Radiante tree.
if(TARGET native_tests)
    add_dependencies(native_tests hybrid_core_tests)
endif()

add_custom_target(renderlab_tests DEPENDS renderlab hybrid_core_tests)
