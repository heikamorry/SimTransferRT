#include "support/V2Cli.h"
#include <QByteArray>
#include <QCoreApplication>
#include <QSaveFile>
#include <stdexcept>

namespace {
// 先写入 QSaveFile，再提交最终报告。写入不完整或提交失败都会使 CLI 报错。
void saveReport(const std::string &path, const std::string &json) {
    QSaveFile output(QString::fromStdString(path));
    const auto bytes = QByteArray::fromStdString(json);
    if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() ||
        !output.commit())
        throw std::runtime_error("cannot save V2 report");
}
} // 匿名命名空间结束

// Qt 入口只负责应用环境和报告落盘策略，参数解析、会话运行和退出码与原生 CLI 共用。
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    app.setOrganizationName("SimTransferLab");
    app.setApplicationName("SimTransferRTCli");
    return rt::v2::runCli(argc, argv, saveReport, "");
}
