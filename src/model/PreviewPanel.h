#pragma once
#include <QJsonObject>
#include <QWidget>
#include <memory>

namespace rt::model {
class PreviewPanel final : public QWidget {
    Q_OBJECT
  public:
    // 在构造 QApplication 之前设置 Qt 与 VTK 共用的 OpenGL 表面格式，让后续窗口按相同要求创建上下文。
    static void setDefaultSurfaceFormat();
    explicit PreviewPanel(QWidget *parent = nullptr);
    ~PreviewPanel() override;
    void openFile(const QString &, const QString &expected = {});
    // 接收完整的网络 BX 对象，交给与本地预览共用的解码流程。面板持有输入字节的副本，
    // 调用方可以复用传输缓冲区。
    void showBxObject(const QByteArray &, const QString &sourceLabel);
    void beginReceiveSession();
    bool fileTaskActive() const;
    void saveFile(const QString &, const QString &archiveDirectory = {});
    void cancel();
    void unload();
    void stop();
    bool busy() const;
    double cameraDistance() const;
    // 返回本次接收会话开始后，在 GUI 线程观测到的各阶段墙钟耗时。
    QJsonObject timingReport() const;
  signals:
    void localActionStarted();
    void fileTaskFinished(bool success);
    void bxObjectFinished(bool success, const QString &detail);

  private:
    struct Impl;
    std::unique_ptr<Impl> p;
};
} // 命名空间 rt::model 结束
