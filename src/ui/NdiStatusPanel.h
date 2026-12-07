#pragma once
#include "protocol/NdiFrameStatus.h"
#include <QFrame>

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QListWidget;
class QTabWidget;

namespace rt::ui {
// 发送端的 NDI 配置面板，用于编辑随帧发送的状态值和 BX 工具句柄绑定。
// 控件和可编辑的配置留在 GUI 线程。会话取得整份快照后，采样线程无需访问 QWidget。
class NdiStatusPanel final : public QFrame {
    Q_OBJECT // 启用 Qt 元对象机制，支持下面声明的信号。
  public:
    // 创建面板及其子控件。传入 parent 时，由父控件管理面板的生命周期。
    explicit NdiStatusPanel(QWidget *parent = nullptr);

    // 返回面板当前配置的只读引用。调用方可以复制它来保存当前快照。
    const v2::NdiFrameStatus &status() const {
        return status_;
    }

    // 返回“随帧发送状态”复选框的勾选状态。
    bool sendsStatus() const;
    // 根据 NDI 数据源的启用状态，更新模式开关和编辑页是否可用。
    void setSourceEnabled(bool enabled);
    // 数据源变化时清空旧绑定。调整模拟工具数时保留仍在源中的句柄配置。
    void setAvailableHandles(const std::vector<std::uint8_t> &handles, bool sourceChanged);
    // 发送期间锁定格式选择。已开启随帧状态时，仍可编辑状态值和工具绑定。
    void setModeLocked(bool locked);

  signals:
    void statusEdited(); // 修改状态值、绑定角色或解除绑定后发出。
    void modeChanged();  // 勾选或取消“随帧发送状态”时发出。

  private:
    // 数据源启用且模式未锁定时可切换格式。数据源启用且已勾选随帧状态时可编辑。
    void updateEnabled();
    void showTool();        // 切换句柄时，显示其角色、适用字段和当前选中项。
    void rebuildBindings(); // 根据 status_.tools 重新填充界面上的绑定列表。

    v2::NdiFrameStatus status_; // 每个已绑定句柄有自己的角色和状态值。
    QCheckBox *mode_;           // 勾选时发送状态前缀，取消勾选时发送原始 BX。
    QTabWidget *tabs_;          // 包含“状态量”和“工具关联”两个编辑页。
    QComboBox *handle_;         // 两个页签共用当前数据源中的 BX 工具句柄。
    QComboBox *role_;           // 为所选句柄指定 PFA 或 CS 导管角色，选择“未关联”可解除绑定。
    QFormLayout *fields_;
    std::array<QComboBox *, v2::NdiStatusFields.size()> values_{};
    QLabel *emptyFields_;
    QListWidget *bindings_;     // 显示已有绑定，选中一条可切换到对应句柄。
    bool sourceEnabled_ = true; // NDI 数据源是否启用。
    bool modeLocked_ = false;   // 是否锁定“随帧发送状态”复选框。
};
} // namespace rt::ui
