# 将可独立测试的模型读写、转换和归档放进 I/O 库，预览面板及 OpenGL 场景另链接 GUI 依赖。
add_library(sim_model_io STATIC Model.cpp Ply.cpp Vtp.cpp Legacy.cpp Archive.cpp Conversion.cpp)
target_link_libraries(sim_model_io PUBLIC Qt6::Core sim_rt_v2 PRIVATE Qt6::Xml VTK::IOCore ${sim_hdf5_library})
add_library(sim_model_ui STATIC PreviewPanel.cpp PreviewPanel.h Scene.cpp)
target_link_libraries(sim_model_ui PUBLIC sim_model_io Qt6::Widgets Qt6::OpenGLWidgets
    VTK::GUISupportQt VTK::RenderingOpenGL2 VTK::RenderingFreeType
    VTK::RenderingAnnotation VTK::InteractionWidgets VTK::InteractionStyle)
target_compile_definitions(sim_model_ui PUBLIC SIM_MODEL_PREVIEW=1)
if(sim_vtk_gles)
    target_compile_definitions(sim_model_ui PRIVATE SIM_VTK_GLES=1)
endif()
if(SIM_GUI_IMMEDIATE_SWAP)
    target_compile_definitions(sim_model_ui PRIVATE SIM_GUI_IMMEDIATE_SWAP=1)
endif()
# 登记 VTK 渲染和交互模块的工厂实现，使运行时能为当前构建创建实际的渲染对象。
vtk_module_autoinit(TARGETS sim_model_ui MODULES VTK::RenderingOpenGL2 VTK::RenderingFreeType VTK::InteractionStyle)
if(WIN32)
    get_filename_component(model_vtk_bin "${VTK_DIR}/../../../bin" ABSOLUTE)
    install(DIRECTORY "${model_vtk_bin}/" DESTINATION bin FILES_MATCHING PATTERN "vtk*.dll")
    install(FILES "$<TARGET_FILE:hdf5::hdf5-shared>" DESTINATION bin)
    install(DIRECTORY "${VTK_DIR}/../../../share/licenses/" DESTINATION share/licenses OPTIONAL)
    install(FILES "${HDF5_DIR}/../COPYING" "${HDF5_DIR}/../COPYING_LBNL_HDF5"
        DESTINATION share/licenses/HDF5 OPTIONAL)
endif()
