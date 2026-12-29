if(PRISM_BUILD_PRISM)
    add_subdirectory(prism)
    add_subdirectory(shader)
    add_subdirectory(tools)
endif()

if(PRISM_BUILD_HYBRID_CORE)
    add_subdirectory(hybrid_core)
endif()

if(PRISM_BUILD_RENDERLAB)
    add_subdirectory(tools/renderlab)
endif()
