RECURSE(
    sample_1_window
    sample_2_application
    sample_3_runtime_mvp
    sample_10_ecs
)

if (GRAPHICS_ENGINE_BUILD_VULKAN AND GRAPHICS_ENGINE_BUILD_GLFW)
    RECURSE(sample_4_clear_frame sample_5_triangle sample_6_textured sample_7_model sample_8_scene_switching
        sample_9_first_3d_game)
endif ()
