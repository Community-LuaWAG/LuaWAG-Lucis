# =============================================================================
#  src/light/CMakeLists.txt
#
#  模块：light（光的数据 / 光池 / 提交集合 / 查询）
#  命名空间：wag::light
#
#  【它为什么是一个独立模块】（C-027）
#    · 光池、句柄、提交集合、CPU 查询、遮挡者池都是**纯数据**，
#      不依赖 GL、不依赖 Lua、不依赖帧线；
#    · 它们可以在无图形环境下单独编译、单独跑探针；
#    · 渲染侧（draw/light/）只消费这里的数据，不自己存一份。
#
#  【依赖】
#    · 本模块当前**不依赖** wag_log / wag_error：池满与失效句柄由调用方
#      （原语层）翻译成报错级别。这样模块可以在没有日志系统的探针里跑。
#    · 若将来要在这里直接记 L1/L2（例如池水位预警），再加 PRIVATE 依赖。
# =============================================================================

add_library(wag_light STATIC
    light.hpp
    light_pool.hpp
    light_pool.cpp
    light_frame.hpp
    light_frame.cpp
    light_query.hpp
    light_query.cpp
    occluder_pool.hpp)

target_include_directories(wag_light PUBLIC ${CMAKE_SOURCE_DIR}/src)

target_link_libraries(wag_light
    PUBLIC  wag_build_config)

set_target_properties(wag_light PROPERTIES
    ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
