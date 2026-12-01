#pragma once
#include "v2/Config.h"

namespace rt::v2 {
// 将发送参数和 CLI 专属选项分别保存。触发报告路径用于在运行期间把相应时序事件交给外部诊断工具。
struct CliOptions {
    Config config;
    std::string transport;
    std::string report;
    std::string handoffTriggerReport;
    std::string fragmentTriggerReport;
    bool help = false;
};

CliOptions parseV2Options(int argc, char **argv);
std::string v2CliHelp();
} // 命名空间 rt::v2 结束
