#pragma once
#include "v2/Config.h"
#include "v2/ProducerWait.h"
#include "v2/WorkerPlacement.h"
#include <QComboBox>
#include <QDialog>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QVBoxLayout>
#include <algorithm>

namespace rt::ui {
class SchedulingDialog final : public QDialog {
  public:
    SchedulingDialog(QWidget *parent, v2::SchedulingOptions current) : QDialog(parent) {
        setObjectName("v2SchedulingDialog");
        setWindowTitle(QStringLiteral("采样与调度"));
        setMinimumWidth(460);
        auto *box = new QVBoxLayout(this);
        box->setContentsMargins(20, 16, 20, 18);
        box->setSpacing(10);
        auto section = [&](const QString &title) {
            auto *label = new QLabel(title);
            label->setObjectName("sectionTitle");
            box->addWidget(label);
        };
        auto form = [&] {
            auto *layout = new QFormLayout;
            layout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
            layout->setHorizontalSpacing(18);
            layout->setVerticalSpacing(8);
            box->addLayout(layout);
            return layout;
        };
        section(QStringLiteral("NDI 采样、EP 采样与发送线程"));
        auto *cpuForm = form();
        cpu_ = new QComboBox;
        cpu_->setObjectName("v2CpuMode");
#ifdef _WIN32
        cpu_->addItem(QStringLiteral("自动选核"), int(v2::CpuMode::Automatic));
#endif
        cpu_->addItem(QStringLiteral("系统默认调度"), int(v2::CpuMode::System));
        if (available_ & (available_ - 1))
            cpu_->addItem(QStringLiteral("手动指定范围"), int(v2::CpuMode::Manual));
        cpuForm->addRow(QStringLiteral("处理器策略"), cpu_);
        allowed_ = new QLineEdit;
        allowed_->setObjectName("v2CpuList");
        allowed_->setMaxLength(192);
        allowed_->setPlaceholderText(QStringLiteral("可输入编号和范围，如 0,2-5"));
        cpuForm->addRow(QStringLiteral("允许的编号"), allowed_);
        cpuHint_ = new QLabel;
        cpuHint_->setObjectName("hint");
        cpuHint_->setWordWrap(true);
        cpuHint_->setMinimumHeight(46);
        box->addWidget(cpuHint_);
        section(QStringLiteral("提前唤醒采样线程"));
        auto *leadForm = form();
        lead_ = new QComboBox;
        lead_->setObjectName("v2LeadMode");
        lead_->addItem(QStringLiteral("自适应（从 2 ms 开始）"), int(v2::LeadMode::Automatic));
        lead_->addItem(QStringLiteral("固定余量"), int(v2::LeadMode::Fixed));
        leadForm->addRow(QStringLiteral("唤醒策略"), lead_);
        const auto labelWidth = fontMetrics().horizontalAdvance(QStringLiteral("处理器策略"));
        auto spin = [&](const char *name, QString label) {
            auto *input = new QSpinBox;
            input->setObjectName(name);
            input->setRange(80, 4000);
            input->setSingleStep(50);
            input->setSuffix(QStringLiteral(" µs"));
            leadForm->addRow(label, input);
            return input;
        };
        ndi_ = spin("v2NdiFixedLead", QStringLiteral("NDI 余量"));
        ep_ = spin("v2EpFixedLead", QStringLiteral("EP 余量"));
        for (int i = 0; i < leadForm->rowCount(); ++i)
            leadForm->itemAt(i, QFormLayout::LabelRole)->widget()->setMinimumWidth(labelWidth);
        leadHint_ = new QLabel;
        leadHint_->setWordWrap(true);
        leadHint_->setObjectName("hint");
        leadHint_->setMinimumHeight(46);
        box->addWidget(leadHint_);
        auto *scope = new QLabel(QStringLiteral("此处的设置从下次发送起生效，关闭程序后恢复启动设置。"));
        scope->setWordWrap(true);
        box->addWidget(scope);
        auto *actions = new QHBoxLayout;
        auto button = [&](const char *name, const QString &title) {
            auto *b = new QPushButton(title);
            b->setObjectName(name);
            b->setAutoDefault(false);
            actions->addWidget(b);
            return b;
        };
        auto *defaults = button("v2SchedulingReset", QStringLiteral("恢复默认"));
        actions->addStretch();
        auto *cancel = button("v2SchedulingCancel", QStringLiteral("取消"));
        apply_ = button("primary", QStringLiteral("应用"));
        apply_->setDefault(true);
        box->addLayout(actions);
        if (current.cpu == v2::CpuMode::Environment) {
            const auto request = v2::runner_detail::workerCpuRequestFromEnvironment();
            current.allowedMask = request.mask;
            current.cpu = request.mask      ? v2::CpuMode::Manual
                          : request.invalid ? v2::CpuMode::System
                                            : v2::CpuMode::Automatic;
        }
        if (current.lead == v2::LeadMode::Environment) {
            const auto fixed = v2::fixedSampleLeadFromEnvironment();
            if (fixed.ndiUs) {
                current.lead = v2::LeadMode::Fixed;
                current.fixedNdiUs = fixed.ndiUs;
                current.fixedEpUs = fixed.epUs;
            }
        }
        cpu_->setCurrentIndex(std::max(0, cpu_->findData(int(current.cpu))));
        allowed_->setText(cpuList(current.allowedMask ? current.allowedMask : available_));
        lead_->setCurrentIndex(current.lead == v2::LeadMode::Fixed ? 1 : 0);
        ndi_->setValue(static_cast<int>(current.fixedNdiUs));
        ep_->setValue(static_cast<int>(current.fixedEpUs));
        connect(cpu_, &QComboBox::currentIndexChanged, this, &SchedulingDialog::refresh);
        connect(allowed_, &QLineEdit::textChanged, this, &SchedulingDialog::refresh);
        connect(lead_, &QComboBox::currentIndexChanged, this, &SchedulingDialog::refresh);
        connect(ndi_, &QSpinBox::valueChanged, this, &SchedulingDialog::refresh);
        connect(ep_, &QSpinBox::valueChanged, this, &SchedulingDialog::refresh);
        connect(defaults, &QPushButton::clicked, this, [this] {
            cpu_->setCurrentIndex(0);
            allowed_->setText(cpuList(available_));
            lead_->setCurrentIndex(0);
            ndi_->setValue(2000);
            ep_->setValue(2000);
        });
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        connect(apply_, &QPushButton::clicked, this, &QDialog::accept);
        refresh();
    }

    v2::SchedulingOptions options() const {
        v2::SchedulingOptions s;
        s.cpu = static_cast<v2::CpuMode>(cpu_->currentData().toInt());
        s.lead = static_cast<v2::LeadMode>(lead_->currentData().toInt());
        if (s.cpu == v2::CpuMode::Manual)
            s.allowedMask = inputMask();
        if (s.lead == v2::LeadMode::Fixed) {
            s.fixedNdiUs = static_cast<unsigned>(ndi_->value());
            s.fixedEpUs = static_cast<unsigned>(ep_->value());
        }
        return s;
    }

  private:
    static QString cpuList(std::uint64_t mask) {
        QStringList names;
        for (unsigned i = 0; i < 64; ++i) {
            if (!(mask & (1ULL << i)))
                continue;
            const auto first = i;
            while (i < 63 && (mask & (1ULL << (i + 1))))
                ++i;
            names << (first == i ? QString::number(i) : QStringLiteral("%1-%2").arg(first).arg(i));
        }
        return names.join(',');
    }

    std::uint64_t inputMask() const {
        static const QRegularExpression interval(
            QStringLiteral("^([0-9]{1,2})(?:-([0-9]{1,2}))?$"));
        std::uint64_t mask = 0;
        for (const auto &piece : allowed_->text().split(',')) {
            const auto match = interval.match(piece.trimmed());
            if (!match.hasMatch())
                return 0;
            const auto begin = match.captured(1).toUInt();
            const auto end = match.captured(2).isEmpty() ? begin : match.captured(2).toUInt();
            if (end < begin || end >= 64)
                return 0;
            for (auto i = begin; i <= end; ++i)
                mask |= 1ULL << i;
        }
        return (mask & ~available_) || !(mask & (mask - 1)) ? 0 : mask;
    }

    void refresh() {
        const auto s = options();
        const bool manual = s.cpu == v2::CpuMode::Manual;
        allowed_->setEnabled(manual);
        apply_->setEnabled(!manual || s.allowedMask);
        if (manual)
            cpuHint_->setText((s.allowedMask
                                   ? QStringLiteral("三条线程共享所填范围。")
                                   : QStringLiteral("请至少选择两个可用编号，范围用短横线连接。")) +
                              QStringLiteral("\n本机可用编号为 %1。").arg(cpuList(available_)));
        else if (s.cpu == v2::CpuMode::System)
            cpuHint_->setText(
                QStringLiteral("由系统决定线程在哪个处理器上运行，停止自动选核和学习。"));
        else
            cpuHint_->setText(
                QStringLiteral("持续出现干扰时，在本次传输的空隙调整选核。\n"
                               "验证通过后可在下次复用，表现变差时恢复系统调度。"));
        const bool fixed = s.lead == v2::LeadMode::Fixed;
        ndi_->setEnabled(fixed);
        ep_->setEnabled(fixed);
        if (fixed)
            leadHint_->setText(
                QStringLiteral(
                    "实际余量不超过各自周期的八分之一。\nNDI 生效值为 %1 µs，EP 生效值为 %2 µs。")
                    .arg(std::min(ndi_->value(), 1000000 / 60 / 8))
                    .arg(std::min(ep_->value(), 1000000 / 50 / 8)));
        else
            leadHint_->setText(QStringLiteral("两路独立调整，每步 50 µs，平稳后回落到 2 ms。\n"
                                              "提前唤醒只增加等待余量，计划采样时刻不变。"));
    }

    const std::uint64_t available_ = v2::runner_detail::manualCpuAvailability();
    QComboBox *cpu_, *lead_;
    QSpinBox *ndi_, *ep_;
    QLineEdit *allowed_;
    QLabel *cpuHint_, *leadHint_;
    QPushButton *apply_;
};
} // namespace rt::ui
