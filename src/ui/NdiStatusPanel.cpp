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
    auto *title = new QLabel(QStringLiteral("NDI 逐帧配置"));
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
    tabs_ = new QTabWidget;
    tabs_->setObjectName("v2NdiStatusTabs");
    tabs_->setAccessibleName(QStringLiteral("NDI 状态配置"));
    layout->addWidget(tabs_, 1);

    auto *fieldsPage = new QWidget;
    auto *fields = new QFormLayout(fieldsPage);
    fields->setContentsMargins(0, 7, 0, 0);
    fields->setHorizontalSpacing(10);
    fields->setVerticalSpacing(4);
    fields->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    fields->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    for (std::size_t i = 0; i < v2::NdiStatusFields.size(); ++i) {
        const auto &field = v2::NdiStatusFields[i];
        auto *value = new QComboBox;
        value->setObjectName(QStringLiteral("v2NdiStatus%1").arg(i));
        for (int j = 0; j < static_cast<int>(field.choices.size()) && field.choices[j]; ++j)
            value->addItem(QStringLiteral("%1 · %2")
                               .arg(j, 2, 16, QChar('0'))
                               .arg(QString::fromUtf8(field.choices[j])),
                           j);
        fields->addRow(buddy(QString::fromUtf8(field.name), value), value);
        connect(value, &QComboBox::currentIndexChanged, this, [this, value, i] {
            status_.values[i] = static_cast<std::uint8_t>(value->currentData().toUInt());
            emit statusEdited();
        });
    }
    tabs_->addTab(fieldsPage, QStringLiteral("状态量"));

    auto *rolesPage = new QWidget;
    auto *rolesLayout = new QVBoxLayout(rolesPage);
    rolesLayout->setContentsMargins(0, 7, 0, 0);
    rolesLayout->setSpacing(6);
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    handle_ = new QComboBox;
    handle_->setObjectName("v2NdiHandle");
    handle_->setMaxVisibleItems(12);
    for (int h = 0; h < 256; ++h)
        handle_->addItem(handleText(h), h);
    handle_->setCurrentIndex(1);
    form->addRow(buddy(QStringLiteral("BX 工具句柄"), handle_), handle_);
    role_ = new QComboBox;
    role_->setObjectName("v2NdiToolRole");
    role_->addItem(QStringLiteral("未关联"), 0);
    role_->addItem(QStringLiteral("PFA 导管"), int(v2::NdiToolRole::Pfa));
    role_->addItem(QStringLiteral("CS 导管"), int(v2::NdiToolRole::Cs));
    form->addRow(buddy(QStringLiteral("导管角色"), role_), role_);
    rolesLayout->addLayout(form);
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
    connect(handle_, &QComboBox::currentIndexChanged, this, &NdiStatusPanel::showRole);
    connect(role_, &QComboBox::currentIndexChanged, this, [this] {
        const auto h = static_cast<std::uint8_t>(handle_->currentData().toUInt());
        const int role = role_->currentData().toInt();
        if (role)
            status_.roles[h] = static_cast<v2::NdiToolRole>(role);
        else
            status_.roles.erase(h);
        rebuildBindings();
        emit statusEdited();
    });
    connect(bindings_, &QListWidget::currentItemChanged, this, [this](QListWidgetItem *item) {
        if (item && item->data(Qt::UserRole).isValid())
            handle_->setCurrentIndex(handle_->findData(item->data(Qt::UserRole)));
    });
}

void NdiStatusPanel::rebuildBindings() {
    const QSignalBlocker block(bindings_);
    bindings_->clear();
    if (status_.roles.empty()) {
        auto *item = new QListWidgetItem(QStringLiteral("尚未关联工具"), bindings_);
        item->setFlags(Qt::NoItemFlags);
    }
    for (const auto &[h, role] : status_.roles) {
        auto *item = new QListWidgetItem(handleText(h) + QStringLiteral("  ·  ") +
                                             role_->itemText(role_->findData(int(role))),
                                         bindings_);
        item->setData(Qt::UserRole, int(h));
        if (int(h) == handle_->currentData().toInt())
            bindings_->setCurrentItem(item);
    }
}

void NdiStatusPanel::showRole() {
    const auto handle = handle_->currentData().toUInt();
    const auto it = status_.roles.find(static_cast<std::uint8_t>(handle));
    const QSignalBlocker block(role_);
    role_->setCurrentIndex(role_->findData(it == status_.roles.end() ? 0 : int(it->second)));
    const QSignalBlocker blockList(bindings_);
    bindings_->setCurrentRow(-1);
    if (it != status_.roles.end()) {
        for (int row = 0; row < bindings_->count(); ++row)
            if (bindings_->item(row)->data(Qt::UserRole).toUInt() == handle) {
                bindings_->setCurrentRow(row);
                break;
            }
    }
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
    tabs_->setEnabled(sourceEnabled_ && sendsStatus());
}
} // namespace rt::ui
