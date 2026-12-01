#pragma once
#include <string>

namespace rt::v2 {
using ReportWriter = void (*)(const std::string &path, const std::string &json);
// Qt 与原生 CLI 共用运行入口。调用方注入保存报告的函数，使运行器独立于两种文件 API。
int runCli(int argc, char **argv, ReportWriter saveReport, const char *errorPrefix);
} // 命名空间 rt::v2 结束
