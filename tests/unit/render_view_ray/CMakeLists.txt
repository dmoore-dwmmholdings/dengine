# DENG-1326: de_view_screen_ray and de_view_world_to_screen (src/render/view_ray.c). Pure math, no
# GPU. CTest names: view_ray.<test>.
de_add_test(NAME view_ray
    SOURCES test_view_ray.c
    LIBS de_render de_gpu de_asset de_ecs de_reflect de_task de_platform de_test_support
    LABELS unit render)
