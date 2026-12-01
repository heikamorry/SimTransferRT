include_guard(GLOBAL)
# 优先采用显式给定的 Boost 根目录，否则查找项目及用户的缓存。
# 以下版本检查会对 Boost 和 Asio 各自的头文件进行核对。
set(SIM_BOOST_ROOT "" CACHE PATH "Boost 1.88.0 include directory containing boost/asio.hpp")
if(SIM_BOOST_ROOT)
    set(_sim_asio_include "${SIM_BOOST_ROOT}")
else()
    find_path(_sim_asio_include boost/asio.hpp NO_CACHE
        HINTS "${PROJECT_SOURCE_DIR}/build/asio-deps/boost_1_88_0"
              "$ENV{LOCALAPPDATA}/SimTransferRT/deps/boost_1_88_0"
              "$ENV{HOME}/.cache/SimTransferRT/deps/boost_1_88_0"
              "$ENV{HOME}/.cache/SimTransferRT/sources/boost_1_88_0"
              "$ENV{XDG_CACHE_HOME}/SimTransferRT/sources/boost_1_88_0")
endif()
set(_sim_boost_ver "")
set(_sim_asio_ver "")
if(EXISTS "${_sim_asio_include}/boost/version.hpp" AND EXISTS "${_sim_asio_include}/boost/asio/version.hpp" AND EXISTS "${_sim_asio_include}/boost/asio.hpp")
    file(STRINGS "${_sim_asio_include}/boost/version.hpp" _sim_boost_ver REGEX "^#define BOOST_VERSION[ \t]+108800([ \t]|$)")
    file(STRINGS "${_sim_asio_include}/boost/asio/version.hpp" _sim_asio_ver REGEX "^#define BOOST_ASIO_VERSION[ \t]+103402([ \t]|$)")
endif()
if(NOT _sim_boost_ver OR NOT _sim_asio_ver)
    message(FATAL_ERROR "Expected Boost 1.88.0 / Boost.Asio 1.34.2 headers in '${_sim_asio_include}'. Run scripts/setup-asio-deps.ps1 on Windows or bash scripts/linux-release.sh core on Linux. For a preinstalled SDK pass -DSIM_BOOST_ROOT=<directory containing boost/asio.hpp>.")
endif()
# 通过接口目标传播头文件目录及平台套接字库，调用方链接这个目标即可继承同一份构建设置。
add_library(sim_asio_headers INTERFACE)
target_include_directories(sim_asio_headers SYSTEM INTERFACE "${_sim_asio_include}")
target_compile_definitions(sim_asio_headers INTERFACE BOOST_ALL_NO_LIB)
if(WIN32)
    target_compile_definitions(sim_asio_headers INTERFACE _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(sim_asio_headers INTERFACE ws2_32 mswsock)
endif()
message(STATUS "Boost 1.88.0 / Asio 1.34.2 headers: ${_sim_asio_include}")
