@echo off
rem 在此命令行会话中把安装目录加入搜索路径，使快捷方式打开后可直接调用随包的工具。
set "PATH=%~dp0;%PATH%"
echo SimTransferCli --help
echo SimRtProbe --help
