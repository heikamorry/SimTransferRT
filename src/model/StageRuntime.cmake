# 并行构建的多个测试程序可能向同一运行目录部署依赖。先锁住该目录，再按需复制 DLL 和平台插件，
# 避免同时改写同一文件。
file(LOCK "${directory}/.model-runtime.lock" TIMEOUT 120)
file(MAKE_DIRECTORY "${directory}/platforms")
foreach(library IN LISTS libraries)
    get_filename_component(name "${library}" NAME)
    file(COPY_FILE "${library}" "${directory}/${name}" ONLY_IF_DIFFERENT)
endforeach()
foreach(plugin IN LISTS platforms)
    get_filename_component(name "${plugin}" NAME)
    file(COPY_FILE "${plugin}" "${directory}/platforms/${name}" ONLY_IF_DIFFERENT)
endforeach()
