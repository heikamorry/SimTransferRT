#pragma once
#include "protocol/NdiFrameStatus.h"
#include <QFrame>

class QCheckBox;
class QComboBox;
class QListWidget;
class QTabWidget;

namespace rt::ui {
// 控件和可编辑的配置留在 GUI 线程。会话取得整份快照后，采样线程无需访问 QWidget。
class NdiStatusPanel final : public QFrame {
    Q_OBJECT
  public:
    explicit NdiStatusPanel(QWidget *parent = nullptr);

    const v2::NdiFrameStatus &status() const {
        return status_;
    }

    bool sendsStatus() const;
    void setSourceEnabled(bool enabled);
    void setModeLocked(bool locked);

  signals:
    void statusEdited();
    void modeChanged();

  private:
    void updateEnabled();
    void showRole();
    void rebuildBindings();
    v2::NdiFrameStatus status_;
    QCheckBox *mode_;
    QTabWidget *tabs_;
    QComboBox *handle_;
    QComboBox *role_;
    QListWidget *bindings_;
    bool sourceEnabled_ = true;
    bool modeLocked_ = false;
};
} // namespace rt::ui
