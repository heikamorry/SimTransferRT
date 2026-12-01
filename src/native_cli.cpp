#include "support/V2Cli.h"
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
// 不依赖 Qt 的命令行入口使用标准库按 UTF-8 路径写报告。显式关闭后检查流状态，以捕获延迟的写入错误。
void saveReport(const std::string &path, const std::string &json) {
    std::ofstream output(std::filesystem::u8path(path), std::ios::binary);
    output << json << '\n';
    output.close();
    if (!output)
        throw std::runtime_error("cannot save V2 report");
}
} // 匿名命名空间结束

int main(int argc, char **argv) {
    return rt::v2::runCli(argc, argv, saveReport, "ERROR: ");
}
