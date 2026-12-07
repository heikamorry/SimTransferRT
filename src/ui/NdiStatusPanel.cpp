#include "ui/NdiStatusPanel.h"
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QVBoxLayout>

namespace rt::ui {
namespace {
QLabel *buddy(const QString &text, QWidget *input) {
    auto *label = new QLabel(text);
    label->setBuddy(input);
    input->setAccessibleName(text);
    return label;
}

QString handleText(int handle) {
    return QStringLiteral("%1  (0x%2)").arg(handle).arg(handle, 2, 16, QChar('0'));
}
} // namespace

NdiStatusPanel::NdiStatusPanel(QWidget *parent) : QFrame(parent) {
    setObjectName("card");
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 10, 14, 9);
    layout->setSpacing(6);
    auto *head = new QHBoxLayout;
    auto *title = new QLabel(QStringLiteral("NDI 工具状态配置"));
    title->setObjectName("sectionTitle");
    head->addWidget(title);
    head->addStretch();
    mode_ = new QCheckBox(QStringLiteral("随帧发送状态"));
    mode_->setObjectName("v2NdiStatusEnabled");
    mode_->setChecked(true);
    mode_->setToolTip(
        QStringLiteral("关闭后仅发送原始 BX，供旧版接收端使用。发送期间不能切换格式。"));
    head->addWidget(mode_);
    layout->addLayout(head);
    auto *selection = new QHBoxLayout;
    handle_ = new QComboBox;
    handle_->setObjectName("v2NdiHandle");
    handle_->setMaxVisibleItems(12);
    handle_->setPlaceholderText(QStringLiteral("无可用句柄"));
    selection->addWidget(buddy(QStringLiteral("BX 工具句柄"), handle_));
    selection->addWidget(handle_, 1);
    role_ = new QComboBox;
    role_->setObjectName("v2NdiToolRole");
    role_->addItem(QStringLiteral("未关联"), 0);
    role_->addItem(QStringLiteral("PFA 导管"), int(v2::NdiToolRole::Pfa));
    role_->addItem(QStringLiteral("CS 导管"), int(v2::NdiToolRole::Cs));
    selection->addWidget(buddy(QStringLiteral("导管角色"), role_));
    selection->addWidget(role_, 1);
    layout->addLayout(selection);
    tabs_ = new QTabWidget;
    tabs_->setObjectName("v2NdiStatusTabs");
    tabs_->setAccessibleName(QStringLiteral("NDI 状态配置"));
    layout->addWidget(tabs_, 1);

    auto *fieldsPage = new QWidget;
    fields_ = new QFormLayout(fieldsPage);
    fields_->setContentsMargins(0, 7, 0, 0);
    fields_->setHorizontalSpacing(10);
    fields_->setVerticalSpacing(4);
    fields_->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    fields_->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    emptyFields_ = new QLabel;
    emptyFields_->setObjectName("muted");
    emptyFields_->setWordWrap(true);
    fields_->addRow(emptyFields_);
    for (std::size_t i = 0; i < v2::NdiStatusFields.size(); ++i) {
        const auto &field = v2::NdiStatusFields[i];
        auto *value = new QComboBox;
        values_[i] = value;
        value->setObjectName(QStringLiteral("v2NdiStatus%1").arg(i));
        for (int j = 0; j < static_cast<int>(field.choices.size()) && field.choices[j]; ++j)
            value->addItem(QStringLiteral("%1 · %2")
                               .arg(j, 2, 16, QChar('0'))
                               .arg(QString::fromUtf8(field.choices[j])),
                           j);
        fields_->addRow(buddy(QString::fromUtf8(field.name), value), value);
        connect(value, &QComboBox::currentIndexChanged, this, [this, value, i] {
            const auto handle = static_cast<std::uint8_t>(handle_->currentData().toUInt());
            const auto tool = status_.tools.find(handle);
            if (tool == status_.tools.end() || tool->second.role != v2::NdiStatusFields[i].role ||
                value->currentIndex() < 0)
                return;
            tool->second.values[i] = static_cast<std::uint8_t>(value->currentData().toUInt());
            emit statusEdited();
        });
    }
    tabs_->addTab(fieldsPage, QStringLiteral("状态量"));

    auto *rolesPage = new QWidget;
    auto *rolesLayout = new QVBoxLayout(rolesPage);
    rolesLayout->setContentsMargins(0, 7, 0, 0);
    rolesLayout->setSpacing(6);
    auto *note = new QLabel(QStringLiteral("按 BX 句柄关联工具。选择“未关联”可解除绑定。"));
    note->setObjectName("muted");
    note->setWordWrap(true);
    rolesLayout->addWidget(note);
    bindings_ = new QListWidget;
    bindings_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Ignored);
    bindings_->setMinimumHeight(62);
    bindings_->setObjectName("v2NdiBindings");
    bindings_->setAccessibleName(QStringLiteral("当前工具关联"));
    bindings_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    rolesLayout->addWidget(bindings_, 1);
    rebuildBindings();
    tabs_->addTab(rolesPage, QStringLiteral("工具关联"));
    auto *hint = new QLabel(QStringLiteral("修改从下一次 NDI 采样生效，适用于模拟与 BX 回放。"));
    hint->setObjectName("muted");
    hint->setWordWrap(true);
    layout->addWidget(hint);
    connect(mode_, &QCheckBox::toggled, this, [this] {
        updateEnabled();
        emit modeChanged();
    });
    connect(handle_, &QComboBox::currentIndexChanged, this, &NdiStatusPanel::showTool);
    connect(role_, &QComboBox::currentIndexChanged, this, [this] {
        if (handle_->currentIndex() < 0)
            return;
        const auto h = static_cast<std::uint8_t>(handle_->currentData().toUInt());
        const int role = role_->currentData().toInt();
        if (role)
            status_.tools.insert_or_assign(h, v2::NdiToolStatus(static_cast<v2::NdiToolRole>(role)));
        else
            status_.tools.erase(h);
        rebuildBindings();
        showTool();
        emit statusEdited();
    });
    connect(bindings_, &QListWidget::currentItemChanged, this, [this](QListWidgetItem *item) {
        if (item && item->data(Qt::UserRole).isValid())
            handle_->setCurrentIndex(handle_->findData(item->data(Qt::UserRole)));
    });
    showTool();
    updateEnabled();
}

void NdiStatusPanel::rebuildBindings() {
    const QSignalBlocker block(bindings_);
    bindings_->clear();
    if (status_.tools.empty()) {
        auto *item = new QListWidgetItem(QStringLiteral("尚未关联工具"), bindings_);
        item->setFlags(Qt::NoItemFlags);
    }
    for (const auto &[h, tool] : status_.tools) {
        auto *item = new QListWidgetItem(handleText(h) + QStringLiteral("  ·  ") +
                                             role_->itemText(role_->findData(int(tool.role))),
                                         bindings_);
        item->setData(Qt::UserRole, int(h));
        if (int(h) == handle_->currentData().toInt())
            bindings_->setCurrentItem(item);
    }
}

void NdiStatusPanel::showTool() {
    const auto handle = handle_->currentData().toUInt();
    const auto it = status_.tools.find(static_cast<std::uint8_t>(handle));
    const bool bound = handle_->currentIndex() >= 0 && it != status_.tools.end();
    const QSignalBlocker block(role_);
    role_->setCurrentIndex(role_->findData(bound ? int(it->second.role) : 0));
    emptyFields_->setText(handle_->count() ? QStringLiteral("请选择该工具的导管角色以设置状态。")
                                          : QStringLiteral("当前数据源中没有可配置的工具。"));
    fields_->setRowVisible(emptyFields_, !bound);
    for (std::size_t i = 0; i < values_.size(); ++i) {
        auto *value = values_[i];
        const QSignalBlocker blockValue(value);
        const bool applicable = bound && it->second.role == v2::NdiStatusFields[i].role;
        value->setCurrentIndex(applicable ? value->findData(int(*it->second.values[i])) : -1);
        value->setEnabled(applicable);
        fields_->setRowVisible(value, applicable);
    }
    const QSignalBlocker blockList(bindings_);
    bindings_->setCurrentRow(-1);
    if (bound) {
        for (int row = 0; row < bindings_->count(); ++row)
            if (bindings_->item(row)->data(Qt::UserRole).toUInt() == handle) {
                bindings_->setCurrentRow(row);
                break;
            }
    }
}

void NdiStatusPanel::setAvailableHandles(const std::vector<std::uint8_t> &handles,
                                         bool sourceChanged) {
    const auto previous = handle_->currentData();
    const QSignalBlocker block(handle_);
    handle_->clear();
    for (auto handle : handles)
        handle_->addItem(handleText(handle), int(handle));
    const int previousIndex = sourceChanged ? -1 : handle_->findData(previous);
    if (previousIndex >= 0)
        handle_->setCurrentIndex(previousIndex);
    else if (!handles.empty())
        handle_->setCurrentIndex(0);

    const auto oldCount = status_.tools.size();
    for (auto it = status_.tools.begin(); it != status_.tools.end();) {
        if (sourceChanged || handle_->findData(int(it->first)) < 0)
            it = status_.tools.erase(it);
        else
            ++it;
    }
    rebuildBindings();
    showTool();
    updateEnabled();
    if (status_.tools.size() != oldCount)
        emit statusEdited();
}

bool NdiStatusPanel::sendsStatus() const {
    return mode_->isChecked();
}

void NdiStatusPanel::setSourceEnabled(bool enabled) {
    sourceEnabled_ = enabled;
    updateEnabled();
}

void NdiStatusPanel::setModeLocked(bool locked) {
    modeLocked_ = locked;
    updateEnabled();
}

void NdiStatusPanel::updateEnabled() {
    mode_->setEnabled(sourceEnabled_ && !modeLocked_);
    const bool editable = sourceEnabled_ && sendsStatus();
    const bool hasTool = editable && handle_->count() > 0;
    handle_->setEnabled(hasTool);
    role_->setEnabled(hasTool);
    tabs_->setEnabled(editable);
}
} // namespace rt::ui
