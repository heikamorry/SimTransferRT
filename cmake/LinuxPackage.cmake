install(FILES "${PROJECT_SOURCE_DIR}/resources/linux/simtransferrt.desktop"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
install(FILES "${PROJECT_SOURCE_DIR}/resources/icons/app-256.png"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps" RENAME simtransferrt.png)
set(sim_doc_dir "${CMAKE_INSTALL_DATADIR}/doc/simtransferrt")
install(FILES "${_sim_asio_include}/LICENSE_1_0.txt" DESTINATION "${sim_doc_dir}/Boost")
# 原生 SDK 将 VTK 及其随附第三方模块的许可声明安装在下列目录，制作 Debian 包时随程序一并收录。
get_filename_component(vtk_sdk_root "${VTK_DIR}/../../.." ABSOLUTE)
install(DIRECTORY "${vtk_sdk_root}/share/licenses/" DESTINATION "${sim_doc_dir}/licenses")
set(CPACK_GENERATOR DEB)
set(CPACK_PACKAGE_NAME simtransferrt)
set(CPACK_PACKAGE_CONTACT "SimTransferRT project")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Real-time NDI and EP UDP communication simulator")
set(CPACK_DEBIAN_PACKAGE_SECTION science)
# 由 shlibdeps 分析二进制依赖。由 Qt 在运行时动态发现的平台插件、图形驱动则显式声明。
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "qt6-qpa-plugins, qt6-wayland, libgl1-mesa-dri")
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "fonts-noto-cjk")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
set(CPACK_PACKAGE_CHECKSUM SHA256)
include(CPack)
