#include "ui/V2Window.h"
#ifdef SIM_MODEL_PREVIEW
#include "model/PreviewPanel.h"
#endif
#include "asio_test_socket.h"
#include "core/SamplingClock.h"
#include "ui/MedicalBackdrop.h"
#include "ui/WaveView.h"
#include "sources/EpReplayChunk.h"
#include "sources/EpWaveformData.h"
#include "sources/AuroraCodec.h"
#include "support/V2CliOptions.h"
#include "v2/WorkerPlacement.h"
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QElapsedTimer>
#include <QDir>
#include <QDialog>
#include <QFile>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QScreen>
#include <QSettings>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QThread>
#include <QMouseEvent>
#include <QWheelEvent>
#include <functional>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool test, const char *message) {
    if (!test)
        throw std::runtime_error(message);
}

rt::v2::CliOptions parse(std::initializer_list<const char *> args) {
    std::vector<std::string> strings{"SimTransferCli"};
    for (auto a : args)
        strings.emplace_back(a);
    std::vector<char *> pointers;
    for (auto &s : strings)
        pointers.push_back(s.data());
    return rt::v2::parseV2Options(static_cast<int>(pointers.size()), pointers.data());
}

void rejects(std::initializer_list<const char *> args) {
    bool rejected = false;
    try {
        (void)parse(args);
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "invalid CLI config accepted");
}

template <class T> T *child(rt::V2Window &w, const char *name) {
    auto *p = w.findChild<T *>(name);
    if (!p)
        throw std::runtime_error(std::string("UI control missing: ") + name);
    return p;
}

bool until(const std::function<bool()> &condition, int timeout = 5000) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeout) {
        QApplication::processEvents();
        if (condition())
            return true;
        QThread::msleep(5);
    }
    return condition();
}

void cli() {
    require(parse({}).config.ndiStatusEnabled &&
                !parse({"--legacy-ndi-bx"}).config.ndiStatusEnabled,
            "NDI status default or legacy override is incorrect");
    require(parse({"--protocol", "v2"}).config.linkMbps == 1000,
            "CLI default must be 1G independent of GUI settings");
    for (const auto &p : std::vector<std::pair<const char *, unsigned>>{
             {"100m", 100}, {"1g", 1000}, {"2g5", 2500}, {"2.5g", 2500}})
        require(parse({"--protocol", "v2", "--network-profile", p.first}).config.linkMbps ==
                    p.second,
                "profile alias failed");
    require(parse({"--network-profile", "100m", "--link-mbps", "100"}).config.linkMbps == 100,
            "matching aliases rejected");
    rejects({"--network-profile", "100m", "--link-mbps", "1000"});
    rejects({"--link-mbps", "1000", "--network-profile", "100m"});
    rejects({"--network-profile", "1g", "--network-profile", "2g5"});
    rejects({"--link-mbps", "10000"});
    rejects({"--protocol", "v1"});
    rejects({"--duration", "nan"});
    rejects({"--duration", "-1"});
    rejects({"--duration", "1x"});
    rejects({"--ep-bytes", "0"});
    rejects({"--ndi-tools", "256"});
    rejects({"--port", "0"});
    rejects({"--fault-module", "0"});
    rejects({"--network-profile"});
    rejects({"--no-ndi", "--no-ep"});
    const auto simulated = parse({"--ep-sample-rate", "18001"}).config;
    require(simulated.epSimulationSampleRateHz == 18001 && !simulated.epBytes && simulated.epReplayFile.empty(),
            "sample rate alone must configure the simulated waveform");
    for (const auto &file : {parse({"--ep-sample-rate", "1234", "--ep-replay", "capture.bin"}).config,
                             parse({"--ep-replay", "capture.bin", "--ep-sample-rate", "1234"}).config})
        require(file.epReplaySampleRateHz == 1234 &&
                    file.epSimulationSampleRateHz == rt::v2::Config{}.epSimulationSampleRateHz &&
                    file.epReplayFile == "capture.bin",
                "file playback rate depends on argument order or changes the simulation rate");
    rejects({"--ep-bytes", "512", "--ep-sample-rate", "2000"});
    rejects({"--ep-sample-rate", "2000", "--ep-bytes", "512"});
    const auto o = parse({"--protocol", "v2", "--duration", "0.125", "--target", "192.0.2.10",
                          "--command-port", "0", "--ep-bytes", "200000", "--ndi-tools", "40",
                          "--observed-link-mbps", "100", "--path-limit-mbps", "1000"});
    require(o.config.durationUs == 125000 && o.config.allowedNackIp == o.config.targetIp,
            "duration/source defaults failed");
    require(rt::v2::effectiveMbps(o.config) == 100 && o.config.epBytes == 200000,
            "effective capacity or exact EP length lost");
}

void iconIdentity() {
    const QIcon icon = rt::ui::appIcon();
    require(!icon.isNull(), "application icon is null");
    const auto sizes = icon.availableSizes();
    // 20 和 40 像素只存在于 PNG 资源组。能取到这些尺寸也验证了资源确已编入程序。
    for (int size : {16, 20, 24, 32, 40, 48, 64, 128, 256})
        require(sizes.contains(QSize(size, size)), "application icon rendition missing");
    // QtGui 自带 PNG 解码器，部署目录即使没有可选的 ICO 插件也能为窗口加载图标。
    require(!QPixmap(":/icons/app-16.png").isNull(), "PNG icon rendition not compiled in");
    // 下拉框和微调框的子控件被样式表接管后不再使用系统箭头，测试同时检查图形资源和引用它们的规则。
    require(!QPixmap(":/icons/chevron-down.png").isNull(), "combo arrow glyph missing");
    require(!QPixmap(":/icons/spin-up.png").isNull(), "spin arrow glyph missing");
    require(!QPixmap(":/icons/spin-down.png").isNull(), "spin arrow glyph missing");
    QFile style(":/styles/light.qss");
    require(style.open(QIODevice::ReadOnly), "stylesheet missing");
    const auto css = QString::fromUtf8(style.readAll());
    for (const char *rule : {"QComboBox::down-arrow", "QSpinBox::up-arrow", "QSpinBox::down-arrow"})
        require(css.contains(QString::fromLatin1(rule)), "arrow style rule missing");
    rt::V2Window w;
    require(!w.windowIcon().isNull(), "window icon not set");
    require(w.windowIcon().availableSizes().contains(QSize(16, 16)),
            "window icon lost its small rendition");
    bool headerMark = false;
    for (auto *label : w.findChildren<QLabel *>()) {
        if (label->width() == 40 && label->height() == 40 && !label->pixmap().isNull())
            headerMark = true;
    }
    require(headerMark, "header mark missing");
}

void schedulingSettings() {
    using namespace rt::v2;
    rt::V2Window w;
    const auto folder = qEnvironmentVariable("SIM_SCHEDULING_SCREENSHOTS");
    if (!folder.isEmpty()) {
        w.resize(1200, 850);
        w.show();
    }
    auto capture = [&](QWidget *widget, const char *name) {
        if (!folder.isEmpty()) {
            QApplication::processEvents();
            require(widget->grab().save(QDir(folder).filePath(name)), "native capture failed");
        }
    };
    auto *button = child<QPushButton>(w, "v2Scheduling");
    auto open = [&] {
        button->click();
        auto *d = child<QDialog>(w, "v2SchedulingDialog");
        require(d->isVisible(), "scheduling dialog did not open");
        return d;
    };
    auto closeDialog = [&](QDialog *d, const char *name) {
        auto *action = d->findChild<QPushButton *>(name);
        require(action && action->isEnabled(), "scheduling action unavailable");
        action->click();
        require(!d->isVisible(), "scheduling dialog did not close");
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    };
    auto *dialog = open();
    auto *cpu = child<QComboBox>(w, "v2CpuMode");
    auto *lead = child<QComboBox>(w, "v2LeadMode");
    auto *ndi = child<QSpinBox>(w, "v2NdiFixedLead");
    auto *ep = child<QSpinBox>(w, "v2EpFixedLead");
    auto *field = child<QLineEdit>(w, "v2CpuList");
    auto *apply = dialog->findChild<QPushButton *>("primary");
    child<QPushButton>(w, "v2SchedulingReset")->click();
    require(apply && !field->isEnabled() && !ep->isEnabled() && !ndi->isEnabled() &&
                ndi->value() == 2000 && ep->value() == 2000, "auto defaults incorrect");
    capture(dialog, "auto.png");
    const auto manual = cpu->findData(int(CpuMode::Manual));
    std::uint64_t mask = 0;
    if (manual >= 0) {
        cpu->setCurrentIndex(manual);
        require(field->isEnabled(), "manual list stayed disabled");
        for (const auto *bad : {"0", "4-2", "1,64", "1,1", "0,,2", "1;2", "0xff"}) {
            field->setText(bad);
            require(!apply->isEnabled(), "bad mask could reach the session");
        }
        capture(dialog, "invalid.png");
        mask = runner_detail::manualCpuAvailability();
        QStringList allowed;
        for (unsigned i = 0; i < 64; ++i)
            if (mask & (1ULL << i))
                allowed << QString::number(i);
        if ((mask & 15) == 15) {
            field->setText("0,2-3");
            mask = 13;
        } else
            field->setText(allowed.join(','));
        require(apply->isEnabled(), "valid mask rejected");
    }
    lead->setCurrentIndex(lead->findData(int(LeadMode::Fixed)));
    require(ndi->isEnabled() && ep->isEnabled(), "fixed leads unavailable");
    ndi->setValue(2250);
    ep->setValue(2100);
    capture(dialog, "manual.png");
    closeDialog(dialog, "primary");
    auto committed = w.selectedConfig().scheduling;
    require(committed.lead == LeadMode::Fixed && committed.fixedNdiUs == 2250 &&
                committed.fixedEpUs == 2100 && committed.allowedMask == mask,
            "dialog values lost in sender config");
    capture(&w, "sender.png");
    dialog = open();
    child<QPushButton>(w, "v2SchedulingReset")->click();
    closeDialog(dialog, "v2SchedulingCancel");
    require(w.selectedConfig().scheduling.fixedNdiUs == 2250, "cancel committed a draft");
    dialog = open();
    child<QPushButton>(w, "v2SchedulingReset")->click();
    cpu = child<QComboBox>(w, "v2CpuMode");
    cpu->setCurrentIndex(cpu->findData(int(CpuMode::System)));
    closeDialog(dialog, "primary");
    require(w.selectedConfig().scheduling.cpu == CpuMode::System &&
                w.selectedConfig().scheduling.lead == LeadMode::Automatic,
            "system scheduling did not remain independent of lead");
    w.setSenderControlsLocked(true);
    require(!button->isEnabled(), "scheduling edited during transmission");
    auto *status = child<QLabel>(w, "v2SchedulingStatus");
    const QJsonObject wait{{"lead_initial_us", 2000}, {"lead_us", 2000}};
    const QJsonObject module{{"producer_wait", wait}};
    const QJsonObject modules{{"1", module}, {"2", module}};
    QJsonObject plan{{"mode", "auto"}, {"reason", "switch_pending"}, {"pending_excluded", "0:3"}};
    plan["target_worker"] = "ndi";
    auto showPlan = [&] {
        w.presentSenderReport(QJsonObject{{"worker_placement", plan}, {"modules", modules}});
    };
    showPlan();
    require(status->text().contains(QStringLiteral("等待切换")) && status->toolTip().contains("0:3") &&
                status->toolTip().contains(QStringLiteral("NDI 采样线程")),
            "pending plan presented as active");
    plan["target_worker"] = "sender";
    showPlan();
    require(status->toolTip().contains(QStringLiteral("UDP 发送线程")), "missing target role");
    plan["target_worker"] = "ndi";
    plan.remove("pending_excluded");
    plan["reason"] = "validating";
    plan["validation_windows"] = 1;
    plan["switches"] = 1;
    plan["excluded"] = "0:3";
    showPlan();
    require(status->text().contains("1/2") && status->toolTip().contains("0:3"),
            "online trial progress missing");
    capture(&w, "validating.png");
    plan["reason"] = "verified";
    showPlan();
    require(status->text().contains(QStringLiteral("已验证")), "verification missing");
    plan["reason"] = "soft_selection";
    plan["reused"] = true;
    showPlan();
    require(status->text().contains(QStringLiteral("复用")), "reused plan not identified");
    plan["rollback"] = true;
    plan["reason"] = "timing_regression";
    plan["sender"] = QJsonObject{{"status", "soft_applied"}};
    showPlan();
    require(status->text().contains(QStringLiteral("恢复系统调度中")), "early rollback confirmation");
    plan["sender"] = QJsonObject{{"status", "restored"}};
    showPlan();
    require(status->text().contains(QStringLiteral("已恢复系统调度")) &&
                !status->toolTip().contains("0:3"), "rollback showed obsolete CPU selection");
    capture(&w, "rollback.png");
    plan["reason"] = "cooldown";
    showPlan();
    require(status->text().contains(QStringLiteral("冷却中")), "cooldown hidden by rollback");
    w.setSenderControlsLocked(false);
    require(button->isEnabled(), "dialog stayed locked");
}

void settingsAndLocking() {
    QSettings().clear();
    {
        rt::V2Window w;
        auto *profile = child<QComboBox>(w, "v2NetworkProfile");
        require(profile->count() == 3 && profile->currentData().toUInt() == 1000,
                "GUI first default must be 1G with exactly three profiles");
        profile->setCurrentIndex(profile->findData(2500));
        require(w.selectedConfig().linkMbps == 2500, "GUI profile not in run config");
        auto *budget = child<QLabel>(w, "v2Budget");
        require(budget->text().contains(QStringLiteral("2500 Mbps")) && budget->toolTip().isEmpty(),
                "capacity preview should update inline without a hover tooltip");
        auto *rate = child<QSpinBox>(w, "v2EpReplayRate");
        auto *file = child<QLineEdit>(w, "v2EpReplay");
        require(!w.findChild<QSpinBox *>("v2EpBytes") && rate->minimum() == 1 && rate->value() == 2000 &&
                    w.selectedConfig().epBytes == 0 &&
                    budget->text().contains(QStringLiteral("200 字节（1 个 UDP 分片）")),
                "automatic simulation must size each frame from the sample rate");
        rate->setValue(18001);
        require(w.selectedConfig().epSimulationSampleRateHz == 18001 &&
                    budget->text().contains(QStringLiteral("1484 字节（2 个 UDP 分片）")),
                "changing the sample rate did not recalculate the largest simulated frame");
        file->setText(QStringLiteral("capture.bin"));
        require(rate->minimum() == 0 && w.selectedConfig().epReplaySampleRateHz == 18001,
                "selecting file replay lost the sample rate");
        rate->setValue(0);
        require(w.selectedConfig().epReplaySampleRateHz == 0, "raw file replay is unavailable");
        file->clear();
        require(rate->minimum() == 1 && w.selectedConfig().epSimulationSampleRateHz == 2000,
                "switching from a raw file left simulation without a sampling rate");
        w.setSenderControlsLocked(true);
        require(!profile->isEnabled(), "profile editable during preparation/running/stopping");
        require(!child<QPushButton>(w, "v2Start")->isEnabled(), "second start allowed while busy");
        w.setSenderControlsLocked(false);
        require(profile->isEnabled(), "profile stayed locked after worker completion");
    }
    {
        rt::V2Window w;
        require(w.selectedConfig().linkMbps == 2500, "profile not restored");
    }
    QSettings().setValue("v2/networkMbps", 10000);
    {
        rt::V2Window w;
        require(w.selectedConfig().linkMbps == 1000, "invalid stored profile not reset to 1G");
    }
}

void ndiEditorSources() {
    QSettings().clear();
    rt::V2Window w;
    auto *handle = child<QComboBox>(w, "v2NdiHandle");
    auto *role = child<QComboBox>(w, "v2NdiToolRole");
    auto *count = child<QSpinBox>(w, "v2NdiTools");
    auto *replay = child<QLineEdit>(w, "v2NdiReplay");
    require(handle->count() == 4 && handle->itemData(0).toInt() == 1 &&
                handle->itemData(3).toInt() == 4 && handle->findData(0) < 0,
            "simulation must offer only its four actual BX handles");
    role->setCurrentIndex(role->findData(2));
    handle->setCurrentIndex(handle->findData(4));
    role->setCurrentIndex(role->findData(1));
    count->setValue(2);
    const auto remaining = w.selectedConfig().initialNdiStatus.tools;
    require(handle->count() == 2 && remaining.size() == 1 && remaining.count(1),
            "reducing simulation tool count must retain only existing handles");
    count->setValue(0);
    require(handle->count() == 0 && !role->isEnabled() &&
                w.selectedConfig().initialNdiStatus.tools.empty(),
            "zero simulated tools must leave no editable or sendable bindings");
    count->setValue(255);
    require(handle->count() == 255 && handle->itemData(254).toInt() == 255,
            "last simulated handle unavailable");
    handle->setCurrentIndex(handle->findData(42));
    role->setCurrentIndex(role->findData(1));

    QTemporaryDir dir;
    rt::aurora::Reply reply;
    rt::aurora::Tool tool;
    tool.handle = 42;
    tool.status = rt::aurora::HandleStatus::Missing;
    reply.tools.push_back(tool);
    tool.handle = 0;
    tool.status = rt::aurora::HandleStatus::Disabled;
    reply.tools.push_back(tool);
    const auto bytes = rt::aurora::encodeBx(reply);
    QFile file(dir.filePath("sparse.bx"));
    require(file.open(QIODevice::WriteOnly) &&
                file.write(reinterpret_cast<const char *>(bytes.data()), bytes.size()) == qint64(bytes.size()),
            "could not write sparse replay fixture");
    file.close();
    replay->setText(file.fileName());
    require(handle->count() == 2 && handle->itemData(0).toInt() == 0 &&
                handle->itemData(1).toInt() == 42 && w.selectedConfig().initialNdiStatus.tools.empty(),
            "replay must discover its own handles and discard simulation bindings");
    role->setCurrentIndex(role->findData(2));
    require(w.selectedConfig().initialNdiStatus.tools.count(0), "real replay handle zero is selectable");
    replay->setText(dir.filePath("missing.bx"));
    require(!handle->count() && w.selectedConfig().initialNdiStatus.tools.empty(),
            "invalid replay path retained stale tool handles");
    replay->clear();
    require(handle->count() == 255 && handle->currentData().toInt() == 1,
            "clearing replay did not restore the actual simulation handles");
}

// 按表格中实际收到的设备帧号重建发送样本，核对经过 UDP 和 GUI 线程交接后的每一行。
void checkSimulatedToolRows(const QTableWidget &grid, int toolCount) {
    require(grid.rowCount() == toolCount && toolCount >= 3 && grid.item(0, 6),
            "receiver table lost a simulated tool or its source frame");
    bool frameOk = false;
    const auto frame = grid.item(0, 6)->text().toUInt(&frameOk);
    require(frameOk, "receiver table has no numeric source frame");
    const auto sent = rt::aurora::decodeBx(rt::aurora::generateSample(toolCount, frame));
    const auto checkComponents = [](const QTableWidgetItem *item, const auto &expected) {
        require(item, "receiver table is missing a pose cell");
        const auto parts = item->text().split(',');
        require(parts.size() == qsizetype(expected.size()), "wrong number of displayed components");
        for (std::size_t i = 0; i < expected.size(); ++i) {
            bool ok = false;
            const auto value = parts.at(qsizetype(i)).toDouble(&ok);
            // 表格显示七位有效数字。
            require(ok && std::abs(value - expected[i]) <= std::abs(expected[i]) * 1e-6,
                    "receiver table changed a transmitted XYZ or WXYZ component");
        }
    };
    for (int row = 0; row < toolCount; ++row) {
        const auto &tool = sent.tools.at(row);
        require(grid.item(row, 0) && grid.item(row, 0)->text() == QString::number(tool.handle),
                "receiver table assigned a pose to the wrong handle");
        checkComponents(grid.item(row, 2), tool.positionMm);
        checkComponents(grid.item(row, 3), tool.quaternion);
    }
    require(grid.item(0, 3)->text() != grid.item(1, 3)->text(),
            "tools on different simulated rays displayed the same quaternion");
}

void liveNdiStatus() {
    QSettings().clear();
    QTemporaryDir reports;
    rt::V2WindowRunOptions options;
    options.archiveDirectory = reports.path();
    rt::V2Window w(nullptr, options);
    w.show();
    const QSize startupSize = w.size();
    auto *panelTabs = child<QTabWidget>(w, "v2NdiStatusTabs");
    QTabWidget *pages = nullptr;
    for (auto *tabs : w.findChildren<QTabWidget *>())
        if (tabs->isAncestorOf(panelTabs)) {
            pages = tabs;
            break;
        }
    require(pages && pages != panelTabs, "main tabs not found");
    auto *mode = child<QCheckBox>(w, "v2NdiStatusEnabled");
    auto *handle = child<QComboBox>(w, "v2NdiHandle");
    auto *role = child<QComboBox>(w, "v2NdiToolRole");
    auto field = [&](int i) {
        return child<QComboBox>(w, qPrintable(QStringLiteral("v2NdiStatus%1").arg(i)));
    };
    for (int i = 0; i < 7; ++i) {
        auto *combo = field(i);
        bool hasBuddy = false;
        for (const auto *label : w.findChildren<QLabel *>())
            hasBuddy |= label->buddy() == combo;
        require(hasBuddy && !combo->isEditable(), "NDI status label/enum input missing");
        require(combo->isHidden() && !combo->isEnabled(), "an unbound tool exposed editable status");
    }
    auto assign = [&](int h, int r) {
        handle->setCurrentIndex(handle->findData(h));
        role->setCurrentIndex(role->findData(r));
    };
    assign(1, 2);
    require(!field(2)->isHidden() && !field(3)->isHidden() && field(6)->isHidden(),
            "CS editor must show its recognition and sheath fields");
    field(2)->setCurrentIndex(field(2)->findData(1));
    field(3)->setCurrentIndex(field(3)->findData(2));
    assign(2, 1);
    field(4)->setCurrentIndex(field(4)->findData(2));
    assign(3, 1);
    const int pfaValues[] = {1, 1, -1, -1, 1, 2, 2};
    for (int i = 0; i < 7; ++i) {
        require(field(i)->isHidden() == (pfaValues[i] < 0), "incorrect PFA status field visibility");
        if (pfaValues[i] >= 0)
            field(i)->setCurrentIndex(field(i)->findData(pfaValues[i]));
    }
    handle->setCurrentIndex(handle->findData(2));
    require(field(4)->currentData().toInt() == 2 && field(6)->currentData().toInt() == 0,
            "two PFA handles shared their status values");
    assign(2, 2);
    assign(2, 1);
    require(field(4)->currentData().toInt() == 0, "role reassignment restored an obsolete value");
    handle->setCurrentIndex(handle->findData(3));
    require(field(6)->currentData().toInt() == 2, "selecting another tool lost the first tool's state");
    const auto evidence = qEnvironmentVariable("SIM_NDI_SCREENSHOTS");
    QJsonObject measurements;
    auto capture = [&](const char *file) {
        if (!evidence.isEmpty()) {
            QApplication::processEvents();
            require(w.grab().save(QDir(evidence).filePath(file)), "could not save native window");
#ifdef SIM_MODEL_PREVIEW
            if (pages->currentIndex() == 1) {
                const auto size = [](QSize s) { return QJsonArray{s.width(), s.height()}; };
                const auto *panel = w.findChild<rt::model::PreviewPanel *>();
                const auto *viewport = child<QWidget>(w, "modelViewport");
                const auto origin = [&](const QWidget *v) {
                    const auto pt = v->mapTo(&w, QPoint());
                    return QJsonArray{pt.x(), pt.y()};
                };
                measurements[file] = QJsonObject{{"window", size(w.size())},
                    {"panel", size(panel->size())}, {"viewport", size(viewport->size())},
                    {"panel_origin", origin(panel)}, {"viewport_origin", origin(viewport)},
                    {"available_screen", size(w.screen()->availableGeometry().size())}};
            }
#endif
        }
    };
    auto checkCompactScroll = [&](const char *name, const char *file) {
        auto *bar = child<QScrollArea>(w, name)->verticalScrollBar();
        QKeyEvent pageDown(QEvent::KeyPress, Qt::Key_PageDown, Qt::NoModifier);
        QApplication::sendEvent(bar, &pageDown);
        require(bar->maximum() > 0 && bar->value() > 0, "short window cannot reach lower controls");
        capture(file);
        bar->setValue(0);
    };
    test::UdpSocket reserve(0, 1);
    const auto port = reserve.localPort();
    reserve.close();
    child<QSpinBox>(w, "v2ReceiverPort")->setValue(port);
    child<QSpinBox>(w, "v2TargetPort")->setValue(port);
    child<QSpinBox>(w, "v2CommandPort")->setValue(0);
    if (!evidence.isEmpty()) {
        pages->setCurrentIndex(1);
        capture("receiver-default-empty.png");
        w.resize(1350, 900);
        capture("receiver-1350-empty.png");
        w.showMaximized();
        capture("receiver-max-empty.png");
#ifdef SIM_MODEL_PREVIEW
        const auto mesh = qEnvironmentVariable("SIM_NDI_REFERENCE_MESH");
        if (!mesh.isEmpty()) {
            auto *preview = w.findChild<rt::model::PreviewPanel *>();
            bool finished = false, success = false;
            auto loaded = QObject::connect(preview, &rt::model::PreviewPanel::fileTaskFinished,
                &w, [&](bool ok) { success = ok; finished = true; });
            preview->openFile(mesh);
            require(until([&] { return finished; }) && success, "could not measure the reference surface");
            QObject::disconnect(loaded);
            capture("receiver-max-mesh.png");
            w.showNormal();
            w.resize(1350, 900);
            capture("receiver-1350-mesh.png");
        }
#endif
        w.showNormal();
        pages->setCurrentIndex(0);
        w.resize(1350, 900);
        capture("sender-status.png");
        panelTabs->setCurrentIndex(1);
        capture("sender-bindings.png");
        panelTabs->setCurrentIndex(0);
        w.resize(1100, 760);
        capture("sender-compact.png");
        QRect previous;
        for (int i = 0; i < 7; ++i) {
            if (field(i)->isHidden())
                continue;
            require(!field(i)->geometry().intersects(previous), "status choices overlap in a compact window");
            previous = field(i)->geometry();
        }
        checkCompactScroll("v2SendScroll", "sender-compact-scrolled.png");
        w.resize(1350, 900);
    }
#ifdef SIM_MODEL_PREVIEW
    // Compare at the desktop reference size even on Qt's 800-pixel virtual screen.
    w.resize(1350, 900);
    pages->setCurrentIndex(1);
    QApplication::processEvents();
    auto *modelPanel = w.findChild<rt::model::PreviewPanel *>();
    const QSize panelBeforeData = modelPanel->size();
    pages->setCurrentIndex(0);
#endif
    auto *receive = child<QPushButton>(w, "v2Receive");
    receive->click();
    require(until([&] {
        return w.reportForExport()["receiver"].toObject()["receiver_port"].toInt() == port;
    }), "status loopback receiver did not start");
    auto *start = child<QPushButton>(w, "v2Start");
    auto *stop = child<QPushButton>(w, "v2Stop");
    auto *grid = child<QTableWidget>(w, "v2NdiToolsTable");
    auto shown = [&](int row, int col, const QString &expected) {
        return grid->item(row, col) && grid->item(row, col)->text().contains(expected);
    };
    auto stopSender = [&] {
        stop->click();
        require(until([&] { return start->isEnabled(); }), "status sender did not stop");
    };
    start->click();
    require(until([&] {
        return shown(0, 7, "CS") && shown(2, 7, "PFA") &&
               shown(0, 9, QStringLiteral("出鞘")) && shown(2, 9, QStringLiteral("入鞘")) &&
               shown(0, 16, QStringLiteral("NaN")) && shown(2, 12, QStringLiteral("NaN")) &&
               shown(1, 16, QStringLiteral("消融准备")) && shown(2, 16, QStringLiteral("消融中")) &&
               shown(3, 13, QStringLiteral("NaN"));
    }), "failed to display the transmitted status and handle-specific sheath states");
    checkSimulatedToolRows(*grid, w.selectedConfig().ndiTools);
    require(until([&] {
        const auto ep = w.reportForExport()["receiver"].toObject()["display"].toObject()["ep"].toObject();
        return ep["timed_replay"].toBool() && ep["total_samples"].isNull() &&
               ep["sample_rate_hz"].toInt() == 2000 && ep["received_in_history"].toInteger() > 0;
    }), "continuous simulation should export received samples with no predetermined total");
    auto *ablation = child<QComboBox>(w, "v2NdiStatus6");
    require(!mode->isEnabled() && ablation->isEnabled(), "live status controls locked incorrectly");
    // Real keyboard input changes the enum during acquisition.
    ablation->setFocus();
    QKeyEvent end(QEvent::KeyPress, Qt::Key_End, Qt::NoModifier);
    QApplication::sendEvent(ablation, &end);
    assign(1, 0);
    pages->setCurrentIndex(1);
    require(until([&] {
        return shown(2, 16, QStringLiteral("消融完成")) && shown(1, 16, QStringLiteral("消融准备")) &&
               shown(0, 13, QStringLiteral("NaN")) && !shown(0, 7, "CS") &&
               shown(1, 7, "PFA") && shown(2, 7, "PFA");
    }), "live edits did not reach the subsequent NDI frames");
    auto *columns = child<QComboBox>(w, "v2NdiColumns");
    require(columns->currentIndex() == 2 && !grid->isColumnHidden(16),
            "scrolling the default view must reach all NDI fields");
    auto *slider = grid->horizontalScrollBar();
#ifdef SIM_MODEL_PREVIEW
    const auto *scene = w.findChild<QWidget *>("modelViewport");
    const auto platform = QGuiApplication::platformName();
    require(scene || platform == "offscreen" || platform == "minimal",
            "native 3D viewport is missing");
    const QSize sceneBeforeScroll = scene ? scene->size() : QSize{};
    const QSize panelBeforeScroll = modelPanel->size();
    if (std::abs(modelPanel->height() - panelBeforeData.height()) > 2 ||
        std::abs(modelPanel->width() - panelBeforeData.width()) > 2)
        throw std::runtime_error(QStringLiteral("3D panel changed from %1x%2 to %3x%4 in a %5x%6 window")
            .arg(panelBeforeData.width()).arg(panelBeforeData.height()).arg(modelPanel->width())
            .arg(modelPanel->height()).arg(w.width()).arg(w.height()).toStdString());
#endif
    QKeyEvent rightmost(QEvent::KeyPress, Qt::Key_End, Qt::NoModifier);
    QApplication::sendEvent(slider, &rightmost);
    require(slider->value() == slider->maximum() &&
                grid->columnViewportPosition(16) + grid->columnWidth(16) <= grid->viewport()->width() + 1,
            "the complete final NDI status column must be reachable by horizontal scrolling");
#ifdef SIM_MODEL_PREVIEW
    require(modelPanel->size() == panelBeforeScroll &&
                (!scene || scene->size() == sceneBeforeScroll),
            "scrolling the NDI table resized the 3D viewport");
#endif
    capture("receiver-last-columns.png");
    slider->setValue(0);
    capture("receiver-live.png");
#ifdef SIM_MODEL_PREVIEW
    auto *pageScroll = child<QScrollArea>(w, "v2ReceiveScroll")->verticalScrollBar();
    child<QPushButton>(w, "v2ShowWave")->click();
    require(until([&] { return pageScroll->value() > 0; }), "EP waveform is not reachable");
    capture("receiver-waveform.png");
    child<QPushButton>(w, "v2ShowTracking")->click();
    require(until([&] { return !pageScroll->value(); }), "cannot return to the 3D tracking workspace");
#endif
    if (!evidence.isEmpty()) {
        w.resize(startupSize);
        capture("receiver-default-live.png");
        columns->setCurrentIndex(1);
        capture("receiver-fields.png");
        w.resize(1100, 760);
        capture("receiver-compact.png");
        checkCompactScroll("v2ReceiveScroll", "receiver-compact-scrolled.png");
        QFile output(QDir(evidence).filePath("layout.json"));
        require(output.open(QIODevice::WriteOnly) &&
                    output.write(QJsonDocument(measurements).toJson()) > 0, "cannot save layout measurements");
    }
    stopSender();
    pages->setCurrentIndex(0);
    mode->setChecked(false);
    start->click();
    require(until([&] {
        return shown(0, 2, ",") && !shown(1, 7, "PFA") &&
               child<QLabel>(w, "v2NdiStatusSummary")->text().contains(QStringLiteral("原始 BX"));
    }), "legacy payload reused a previous frame's application status");
    stopSender();
    receive->click();
    require(until([&] { return child<QSpinBox>(w, "v2ReceiverPort")->isEnabled(); }),
            "status loopback receiver did not stop");
}

void presentation() {
    rt::V2Window w;
    require(w.reportForExport()["receiver"].toObject().isEmpty(),
            "a window without a receiver session must export an empty receiver report");
    QJsonArray rows{QJsonObject{{"requirement", "sampling"},
                                {"measurement", "all intervals"},
                                {"threshold", "<1000us"},
                                {"measured", 1000},
                                {"status", "fail"},
                                {"reason", "threshold reached"}},
                    QJsonObject{{"requirement", "hardware"},
                                {"status", "not_tested"},
                                {"reason", "no common hardware clock"}}};
    w.presentSenderReport(QJsonObject{{"acceptance", rows}});
    auto *acceptance = child<QTableWidget>(w, "v2Acceptance");
    require(acceptance->columnCount() == 6 && acceptance->rowCount() == 2,
            "six acceptance columns missing");
    require(acceptance->item(0, 4)->text() == QStringLiteral("失败") &&
                acceptance->item(1, 4)->text() == QStringLiteral("未检测"),
            "failed/unmeasured row rendered as pass");
    w.presentSenderReport(QJsonObject{
        {"acceptance", QJsonArray{QJsonObject{{"status", "running"}}}}});
    require(acceptance->item(0, 4)->text() == QStringLiteral("进行中"),
            "pending initial transmissions must render as running");
    const QJsonObject tool{{"handle", 1},
                           {"state", "valid"},
                           {"position", QJsonArray{10.0, 20.0, 30.0}},
                           {"quaternion", QJsonArray{1.0, 0.0, 0.0, 0.0}},
                           {"quality", 0.0},
                           {"source_frame", 8},
                           {"port_status", 0}};
    QJsonObject ndi{{"stale", false}, {"tools", QJsonArray{tool}}};
    QJsonObject view{{"ndi", ndi},
                     {"ep", QJsonObject{{"frame_id", 3}, {"bytes", 204800}, {"stale", false}}},
                     {"status", QJsonObject{{"sequence", 5}, {"text", "ready"}}}};
    w.presentReceiverReport(QJsonObject{{"display", view}});
    auto *tools = child<QTableWidget>(w, "v2NdiToolsTable");
    require(tools->rowCount() == 1 && tools->item(0, 2)->text().contains("10"),
            "valid position not shown");
    require(tools->editTriggers() == QAbstractItemView::NoEditTriggers,
            "receiver data can be edited via a mouse or keyboard trigger");
    for (int col = 0; col < tools->columnCount(); ++col)
        require(tools->item(0, col) && !(tools->item(0, col)->flags() & Qt::ItemIsEditable),
                "a receiver data cell advertises edit support");
    require(tools->item(0, 16)->text() == "NaN", "raw BX must show absent ablation as NaN");
    // 老报告的角色仍可显示，但其顶层七项状态没有逐句柄采样值。
    auto legacyTool = tool;
    legacyTool["role"] = int(rt::v2::NdiToolRole::Pfa);
    auto legacyNdi = ndi;
    legacyNdi["tools"] = QJsonArray{legacyTool};
    legacyNdi["status_values"] = QJsonArray{1, 1, 0, 0, 2, 2, 3};
    view["ndi"] = legacyNdi;
    w.presentReceiverReport(QJsonObject{{"display", view}});
    require(child<QLabel>(w, "v2NdiStatusSummary")->text().contains(QStringLiteral("旧版整帧状态")) &&
                tools->item(0, 7)->text().contains("PFA") && tools->item(0, 16)->text() == "NaN",
            "legacy frame-wide values presented as a tool sample");
    auto missing = tool;
    missing["state"] = "missing";
    ndi["tools"] = QJsonArray{missing};
    view["ndi"] = ndi;
    w.presentReceiverReport(QJsonObject{{"display", view}});
    require(tools->item(0, 2)->text() == QStringLiteral("无有效位置") &&
                tools->item(0, 3)->text() == QStringLiteral("无有效姿态"),
            "Missing reused an old position or quaternion");
    ndi["tools"] = QJsonArray{tool};
    ndi["stale"] = true;
    view["ndi"] = ndi;
    w.presentReceiverReport(QJsonObject{{"display", view}});
    require(tools->item(0, 1)->text() == QStringLiteral("已过期") &&
                tools->item(0, 2)->text() == QStringLiteral("无有效位置"),
            "stale position presented as fresh");
    require(child<QLabel>(w, "v2StatusState")->text().contains("ready"),
            "independent status not applied");
    for (const auto &row : w.reportForExport()["acceptance"].toArray()) {
        const auto r = row.toObject();
        if (r["id"].toString() == "gui_local_joint_delivery")
            require(r["status"].toString() == "not_tested",
                    "unpaired GUI reports falsely accepted");
    }
}

void waveformFloatReplay() {
    rt::ui::WaveView wave;
    // Binary32 fixtures in wire order, including a missing sample and a late negative spike.
    rt::Bytes data(392 * 4, 0);
    data[3] = 0x3e; // +0.125 mV
    data[256 * 4 + 2] = 0xc0;
    data[256 * 4 + 3] = 0x7f; // quiet NaN
    data.back() = 0xbe; // -0.125 mV
    wave.showPayload(std::make_shared<const rt::Bytes>(data));
    require(wave.sampleCount() == 392 && wave.millivoltsAt(0) == 0.125f &&
                std::isnan(wave.millivoltsAt(256)) && wave.millivoltsAt(391) == -0.125f,
            "float32 preview lost byte order, a time slot, or samples beyond index 255");
    wave.setSampleRateHz(1000);
    require(wave.sampleRateHz() == 1000 && wave.sampleCount() == 392,
            "time scale change altered the frame");
    data.push_back(0);
    wave.showPayload(std::make_shared<const rt::Bytes>(data));
    require(!wave.sampleCount() && !wave.payloadStatus().isEmpty(),
            "misaligned EP input silently truncated or retained the previous waveform");
}

void timedWaveNavigation() {
    rt::ui::WaveView wave;
    wave.resize(900, 240);
    auto deliver = [&](unsigned first, unsigned count) {
        auto bytes = rt::ep::makeReplayChunk(1, 2000, 120000, first, count);
        wave.showPayload(std::make_shared<const rt::Bytes>(std::move(bytes)));
    };
    deliver(0, 4000);
    require(wave.totalSamples() == 120000 && wave.sampleCount() == 4000,
            "the complete recording appeared before its samples arrived");
    const QPointF start = wave.plotRect().center(), end = start + QPointF(70, 24);
    auto mouse = [&](QEvent::Type type, QPointF at, Qt::MouseButton button, Qt::MouseButtons down) {
        QMouseEvent event(type, at, wave.mapToGlobal(at), button, down, Qt::NoModifier);
        QApplication::sendEvent(&wave, &event);
    };
    auto matches = [](QPointF a, QPointF b) {
        return std::abs(a.x() - b.x()) < 1e-6 && std::abs(a.y() - b.y()) < 1e-8;
    };
    auto wheel = [&](int delta) {
        QWheelEvent event(start, wave.mapToGlobal(start), {}, QPoint(0, delta), Qt::NoButton,
                          Qt::NoModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(&wave, &event);
    };
    const auto anchor = wave.signalAt(start);
    mouse(QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
    deliver(4080, 40);
    require(matches(wave.signalAt(start), anchor), "new samples moved the initial drag anchor");
    mouse(QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
    mouse(QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton);
    require(matches(wave.signalAt(end), anchor), "two-axis drag lost the grabbed signal point");
    deliver(4000, 80);
    require(wave.receivedSampleCount() == 4120 && wave.sampleCount() == 4120 &&
                matches(wave.signalAt(end), anchor),
            "reordered samples must repair history without moving a manually chosen viewport");
    const auto time = wave.millisecondsPerDivision(), voltage = wave.voltagePerDivision();
    const auto fixed = wave.signalAt(start);
    wheel(120);
    require(wave.millisecondsPerDivision() < time && wave.voltagePerDivision() < voltage &&
                matches(wave.signalAt(start), fixed), "wheel up did not zoom both axes at cursor");
    wheel(-120);
    require(std::abs(wave.millisecondsPerDivision() - time) < 1e-6 &&
                std::abs(wave.voltagePerDivision() - voltage) < 1e-8,
            "wheel down did not restore the original scale");
    mouse(QEvent::MouseButtonDblClick, start, Qt::LeftButton, Qt::LeftButton);
    const auto earlier = wave.signalAt(start);
    deliver(4120, 40);
    require(wave.signalAt(start).x() > earlier.x(), "double click failed to resume live follow");
}

void widgetTimingEvidence() {
    rt::V2Window w;
    QJsonObject view;
    auto apply = [&] { w.presentReceiverReport(QJsonObject{{"display", view}}); };
    auto evidence = [&] {
        return w.reportForExport()["receiver"].toObject()["ui_observations"].toObject()["modules"]
            .toArray();
    };
    const auto completed = static_cast<qint64>(rt::monotonicUs()) - 50000;
    QJsonObject frame{{"frame_id", 17}, {"host_completed_us", completed}, {"stale", false}};
    view["ndi"] = frame;
    apply();
    const auto ndiOnly = evidence();
    require(ndiOnly.size() == 2 &&
                ndiOnly.at(0).toObject().value("widget_updated_frames").toInteger() == 1 &&
                ndiOnly.at(1).toObject()["max_update_endpoint"].isNull() &&
                ndiOnly.at(1).toObject().value("widget_updated_frames").toInteger() == 0,
            "an NDI widget update must only count toward NDI");
    view["ep"] = frame;
    apply();
    const auto both = evidence();
    for (const auto &value : both) {
        const auto module = value.toObject();
        require(!module.contains("worst_frame"), "disabled trace exported GUI diagnostics");
        const auto endpoint = module["max_update_endpoint"].toObject();
        require(endpoint["frame_id"].toInt() == 17 && endpoint["completed_us"].toInteger() == completed &&
                    endpoint["widget_updated_us"].toInteger() - completed ==
                        module["max_complete_to_widget_update_us"].toInteger() &&
                    endpoint["tab_index"].toInt(-1) == w.findChild<QTabWidget *>()->currentIndex() &&
                    endpoint["visible"].toBool() == w.isVisible() &&
                    endpoint["minimized"].toBool() == w.isMinimized(),
                "formal endpoint must describe the frame and window at the original maximum");
        require(module["widget_updated_frames"].toInteger() == 1 &&
                    module["updates_after_one_module_period"].toInteger() == 1 &&
                    module["max_complete_to_widget_update_us"].toInteger() >= 50000,
                "distinct frames with the same ID in NDI and EP must retain their actual lateness");
    }
    frame["stale"] = true;
    view["ndi"] = frame;
    apply();
    require(evidence() == both, "freshness changes must not count as a second frame");
    frame["frame_id"] = 18;
    view["stopped"] = true;
    view["ndi"] = frame;
    view["ep"] = frame;
    apply();
    require(evidence() == both, "a stopped display snapshot must not count as a live frame");

    view["stopped"] = false;
    QJsonObject ep{{"frame_id", 1001}, {"samples", QJsonArray{3, 35, 67}}, {"stale", false}};
    view["ep"] = ep;
    apply();
    auto *epState = child<QLabel>(w, "v2EpState");
    require(epState->text().contains("1001"), "EP label must show the current frame");
    const auto count = evidence().at(1).toObject()["widget_updated_frames"].toInteger();
    ep["frame_id"] = 1002;
    view["ep"] = ep;
    apply();
    require(epState->text().contains("1002") &&
                evidence().at(1).toObject()["widget_updated_frames"].toInteger() == count + 1,
            "identical EP samples in a new frame must still update the label and frame count");
}

void widgetFrameTimingTrace() {
    rt::ui::WidgetFrameTiming worst;
    require(worst.json().isNull(), "a module without queued frames must not report a sample");
    using Drain = rt::ui::WidgetFrameDrain;
    worst.retainWorst({9, 2, Drain::FrameEvent, 1000, 1020, 51020, 51120, 51180});
    worst.retainWorst({10, 1, Drain::Timer, 65000, 65001, 65002, 65003, 65004});
    const auto row = worst.json().toObject();
    require(row["frame_id"].toInteger() == 9 && row["drain"].toString() == "frame_event" &&
                row["queue_depth_at_enqueue"].toInt() == 2 &&
                row["complete_to_enqueue_us"].toInteger() == 20 &&
                row["enqueue_to_batch_us"].toInteger() == 50000 &&
                row["batch_to_apply_us"].toInteger() == 100 &&
                row["apply_to_update_us"].toInteger() == 60 &&
                row["complete_to_update_us"].toInteger() == 50180,
            "GUI worst trace lost the delayed frame or mixed timestamps from other frames");
    auto wake = std::make_shared<rt::ui::WidgetWakeTiming>(11, 2, 80);
    rt::ui::WidgetFrameTiming first{80, 1, Drain::Timer, 1000, 1010, 1020, 1021, 1025, wake};
    const auto beforePost = first.json().toObject()["wake"].toObject();
    require(!beforePost["inherited"].toBool() && beforePost["post_started_us"].isNull() &&
                beforePost["drain_event_sequence"].isNull() && !beforePost["drained_by_this_event"].toBool(),
            "a timer-drained frame must preserve its pending notification");
    wake->postStarted.store(1040);
    wake->postReturned.store(1042);
    wake->eventEntered.store(1050);
    rt::ui::WidgetFrameTiming next{81, 1, Drain::FrameEvent, 1043, 1045, 1051, 1053, 1060,
                                    wake, 11, true};
    const auto arrived = next.json().toObject()["wake"].toObject();
    require(arrived["inherited"].toBool() && arrived["origin_module_id"].toInt() == 2 &&
                arrived["origin_frame_id"].toInteger() == 80 && arrived["event_entered_us"].toInteger() == 1050 &&
                arrived["post_returned_us"].toInteger() == 1042 && arrived["drained_by_this_event"].toBool(),
            "a later frame can inherit the notification of a frame already drained by a timer");
    const auto finished = first.json().toObject()["wake"].toObject();
    require(finished["post_returned_us"].toInteger() == 1042 && !finished["drained_by_this_event"].toBool(),
            "later delivery cannot change which code drained the retained frame");
    next.drainWakeSequence = 12;
    const auto otherEvent = next.json().toObject()["wake"].toObject();
    require(otherEvent["drain_event_sequence"].toInteger() == 12 &&
                !otherEvent["drained_by_this_event"].toBool(),
            "a different event sequence must not be attributed to the retained wake");
    auto racingWake = std::make_shared<rt::ui::WidgetWakeTiming>(13, 1, 90);
    racingWake->postStarted.store(9001);
    racingWake->eventEntered.store(9003);
    rt::ui::WidgetFrameTiming racing{90, 1, Drain::FrameEvent, 8990, 9000, 9004, 9005, 9010,
                                     racingWake, 13, false};
    const auto inPost = racing.json().toObject()["wake"].toObject();
    require(inPost["event_entered_us"].toInteger() == 9003 && inPost["post_returned_us"].isNull(),
            "a GUI event need not wait for the return from postEvent");
    racingWake->postReturned.store(9020);
    require(racing.json().toObject()["wake"].toObject()["post_returned_us"].toInteger() == 9020,
            "a late producer return must remain observable on the retained wake");
}

void liveLifecycle() {
    QSettings().clear();
    QTemporaryDir reports;
    require(reports.isValid(), "could not create temporary report directory");
    rt::V2WindowRunOptions options;
    options.fragmentTrace = true;
    options.archiveDirectory = reports.path();
    rt::V2Window w(nullptr, options);
    w.show();
    const QDir archive(options.archiveDirectory);
    const auto archivedBefore = archive.entryList({"*.json"}, QDir::Files).size();
    test::UdpSocket reserve(0, 1);
    const auto port = reserve.localPort();
    reserve.close();
    child<QSpinBox>(w, "v2ReceiverPort")->setValue(port);
    child<QSpinBox>(w, "v2TargetPort")->setValue(port);
    child<QSpinBox>(w, "v2CommandPort")->setValue(0);
    child<QSpinBox>(w, "v2EpReplayRate")->setValue(18001);
    child<QSpinBox>(w, "v2Duration")->setValue(1);
    auto *receive = child<QPushButton>(w, "v2Receive");
    receive->click();
    require(until([&] {
                return w.reportForExport()["receiver"].toObject()["receiver_port"].toInt() == port;
            }),
            "receiver failed to publish ready baseline");
    auto *start = child<QPushButton>(w, "v2Start");
    auto *tabs = w.findChild<QTabWidget *>();
    require(tabs, "missing sender/receiver tabs");
    tabs->setCurrentIndex(1);
    start->click();
    require(!w.reportForExport()["sender"].toObject()["run_id"].toString().isEmpty(),
            "live export on the receiver page lost the active sender");
    require(!child<QComboBox>(w, "v2NetworkProfile")->isEnabled(), "real run did not lock profile");
    require(until([&] {
                return child<QTableWidget>(w, "v2NdiToolsTable")->rowCount() > 0;
            }),
            "formal C++ receiver/GUI did not consume BX");
    require(until([&] {
                return start->isEnabled();
            }),
            "timed run failed to stop and unlock");
    require(until([&] {
                return w.reportForExport()["joint_scope"].toObject()["eligible"].toBool();
            }),
            "same-window loopback joint scope was not established");
    auto *wave = dynamic_cast<rt::ui::WaveView *>(child<QWidget>(w, "v2Waveform"));
    require(wave, "EP waveform widget is missing");
    const auto &samples = rt::ep::EcgTemplate;
    require(wave->isTimedReplay() && wave->sampleRateHz() == 18001 && wave->sampleCount() > samples.size() &&
                wave->millivoltsAt(1) == samples[1] &&
                wave->millivoltsAt(samples.size()) == samples[0] &&
                wave->millivoltsAt(samples.size() + 1) == samples[1],
            "GUI loopback lost the sample clock or the template across frames and UDP fragments");
    int jointlyChecked = 0;
    for (const auto &row : w.reportForExport()["acceptance"].toArray()) {
        const auto r = row.toObject();
        if (r["id"].toString() == "gui_local_joint_delivery") {
            require(r["status"].toString() == "pass",
                    "paired bounded ledgers/consumer counts disagree");
            ++jointlyChecked;
        }
    }
    require(jointlyChecked == 2, "joint export omitted one module");
    const auto observed = w.reportForExport()["receiver"].toObject()["ui_observations"]
                              .toObject()["modules"].toArray();
    require(observed.size() == 2, "missing per-module GUI timing");
    for (const auto &value : observed) {
        const auto module = value.toObject();
        const auto worst = module["worst_frame"].toObject();
        const auto wake = worst["wake"].toObject();
        const bool frameEvent = worst["drain"].toString() == "frame_event";
        require(wake["sequence"].toInteger() > 0 &&
                    wake["drained_by_this_event"].toBool() == frameEvent &&
                    (frameEvent ? wake["drain_event_sequence"] == wake["sequence"]
                                : wake["drain_event_sequence"].isNull()) &&
                    (!frameEvent || (wake["event_entered_us"].toInteger() > 0 &&
                                     wake["event_entered_us"].toInteger() <= worst["batch_taken_us"].toInteger())),
                "recorded wake does not match the event that took this frame");
        require(worst["queue_depth_at_enqueue"].toInt() > 0 &&
                    worst["complete_to_update_us"].toInteger(-1) ==
                        module["max_complete_to_widget_update_us"].toInteger() &&
                    worst["completed_us"].toInteger() <= worst["enqueued_us"].toInteger() &&
                    worst["enqueued_us"].toInteger() <= worst["batch_taken_us"].toInteger() &&
                    worst["batch_taken_us"].toInteger() <= worst["apply_started_us"].toInteger() &&
                    worst["apply_started_us"].toInteger() <= worst["widget_updated_us"].toInteger(),
                "actual widget timing and the retained acceptance sample must agree");
    }
    auto senderRefreshCalls = [&] {
        return w.reportForExport()["receiver"].toObject()["ui_work"].toObject()["sender_refresh"]
            .toObject()["calls"].toInteger();
    };
    require(senderRefreshCalls() == 1,
            "receiver page must finalize the sender without periodic sender table refreshes");
    auto *stats = child<QTableWidget>(w, "v2SenderStats");
    require(stats->item(0, 1)->text().toULongLong() > 0 &&
                stats->item(1, 1)->text().toULongLong() > 0,
            "independent modules did not run");
    // 第二轮仍使用自动源端口，验证正在运行且已锁定对端的接收器能收到新一轮数据。
    const auto first = w.reportForExport()["sender"].toObject();
    // 本轮在打开套接字前因容量检查失败，先前分配的端口应当仍可继续使用。
    child<QComboBox>(w, "v2NetworkProfile")->setCurrentIndex(0);
    child<QSpinBox>(w, "v2PathLimit")->setValue(1);
    child<QSpinBox>(w, "v2EpReplayRate")->setValue(1000000);
    start->click();
    require(until([&] {
                return start->isEnabled();
            }),
            "capacity rejection did not finish");
    const auto rejected = w.reportForExport()["sender"].toObject();
    require(!rejected["error"].toString().isEmpty() && rejected["local_port"].toInt() == 0 &&
                !rejected["preflight"].toObject().value("feasible").toBool(true),
            "expected rejection before socket bind");
    child<QComboBox>(w, "v2NetworkProfile")->setCurrentIndex(1);
    child<QSpinBox>(w, "v2PathLimit")->setValue(0);
    child<QSpinBox>(w, "v2EpReplayRate")->setValue(2000);
    start->click();
    tabs->setCurrentIndex(0);
    require(senderRefreshCalls() == 1, "returning to the sender page did not refresh it immediately");
    require(until([&] {
                return start->isEnabled() &&
                       w.reportForExport()["joint_scope"].toObject()["eligible"].toBool();
            }),
            "automatic source port lost the running receiver on restart");
    const auto second = w.reportForExport();
    const auto secondSender = second["sender"].toObject();
    const auto secondReceiver = second["receiver"].toObject();
    require(secondSender["run_id"] != first["run_id"] &&
                first["local_port"] == secondSender["local_port"],
            "sender changed automatic endpoint");
    require(secondReceiver["source_rejected"].toInteger() == 0,
            "second run was rejected by peer pinning");
    for (const auto &value : second["acceptance"].toArray()) {
        const auto row = value.toObject();
        if (row["id"] == "gui_local_joint_delivery")
            require(row["status"] == "pass", "second-run frames missing");
    }
    // 跨会话累计计数可能回落，此时不能直接减去上一轮的基线。
    auto reset = secondReceiver;
    auto modules = reset["modules"].toObject();
    auto ep = modules["2"].toObject();
    auto ledger = ep["ledger"].toObject();
    ledger["count"] = "0";
    ep["ledger"] = ledger;
    ep["consumed"] = 0;
    modules["2"] = ep;
    reset["modules"] = modules;
    w.presentReceiverReport(reset);
    for (const auto &value : w.reportForExport()["acceptance"].toArray()) {
        const auto row = value.toObject();
        if (row["module_id"].toInt() == 2 && row["id"] == "gui_local_joint_delivery") {
            require(row["status"] == "not_tested", "regressed counters falsely eligible");
            require(row["measured"].toString().contains(QStringLiteral("consumed_delta=未检测")),
                    "regressed counters displayed as valid counts");
        }
    }
    w.presentReceiverReport(secondReceiver);
    child<QComboBox>(w, "v2NetworkProfile")->setCurrentIndex(0);
    start->click();
    child<QPushButton>(w, "v2Stop")->click();
    require(!child<QComboBox>(w, "v2NetworkProfile")->isEnabled(),
            "profile unlocked before Stop join");
    require(until([&] {
                return start->isEnabled();
            }),
            "quick Stop did not complete");
    receive->click();
    require(until([&] {
                return child<QSpinBox>(w, "v2ReceiverPort")->isEnabled();
            }),
            "receiver Stop did not complete");
    const auto stopped = w.reportForExport()["receiver"].toObject();
    const auto receiveLoop = stopped["receive_loop"].toObject();
    for (const auto key :
         {"extra_batches", "extra_datagrams", "forced_timer_polls", "nack_batches_socket_readable",
          "nack_batches_socket_not_readable", "nack_batches_socket_readability_unknown"})
        require(receiveLoop.value(key).toInteger(-1) >= 0,
                "live export lost receive-loop counters");
    const auto epReport = stopped["modules"].toObject().value("2").toObject();
    const auto outcomes = epReport["fragment_outcomes"].toObject();
    require(outcomes.value("original").toObject().value("accepted").toInteger() > 0 &&
                outcomes.value("retry").toObject().contains("after_expiry") &&
                epReport.value("expired_frame_samples").isArray(),
            "live GUI export omitted receiver fragment or expiry evidence");
    auto stoppedView = stopped["display"].toObject();
    require(stopped["final"].toBool() && stoppedView["stopped"].toBool() &&
                stoppedView["ndi"].toObject().value("stale").toBool() &&
                stoppedView["ep"].toObject().value("stale").toBool(),
            "final receiver view still presented live data");
    require(stopped["modules"].toObject().value("2").toObject().value("completed").toInteger() > 0,
            "stopping the display discarded the receive ledger");
    auto *toolsTable = child<QTableWidget>(w, "v2NdiToolsTable");
    require(toolsTable->rowCount() > 0 &&
                toolsTable->item(0, 1)->text() == QStringLiteral("接收已停止") &&
                child<QLabel>(w, "v2EpState")->text().contains(QStringLiteral("接收已停止")),
            "widgets showed a live view after stop");
    test::UdpSocket busy(port, 1);
    receive->click();
    require(until([&] {
                return child<QSpinBox>(w, "v2ReceiverPort")->isEnabled();
            }),
            "receiver bind failure did not finish");
    require(toolsTable->rowCount() == 0 &&
                child<QLabel>(w, "v2EpState")->text() == QStringLiteral("电生理尚未收到") &&
                w.reportForExport()["receiver"].toObject().isEmpty(),
            "failed restart displayed the old session");
    busy.close();
    receive->click();
    require(w.reportForExport()["receiver"].toObject().isEmpty(),
            "previous receiver report survived restart");
    require(until([&] {
                return !child<QSpinBox>(w, "v2ReceiverPort")->isEnabled();
            }),
            "receiver restart failed");
    require(!w.reportForExport()["joint_scope"].toObject()["eligible"].toBool(),
            "receiver restart reused prior session baseline");
    receive->click();
    require(until([&] {
                return child<QSpinBox>(w, "v2ReceiverPort")->isEnabled();
            }),
            "receiver second Stop failed");
    require(until([&] {
                return archive.entryList({"*.json"}, QDir::Files).size() >= archivedBefore + 4;
            }),
            "four runs were not independently archived");
}
} // 匿名命名空间结束

int main(int argc, char **argv) {
#ifdef SIM_MODEL_PREVIEW
    rt::model::PreviewPanel::setDefaultSurfaceFormat();
#endif
    QApplication app(argc, argv);
    app.setOrganizationName("SimTransferTests");
    app.setApplicationName("V2UiTests");
    QStandardPaths::setTestModeEnabled(true);
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    try {
        if (app.arguments().contains("--scheduling-only")) {
            QFile style(":/styles/light.qss");
            require(style.open(QIODevice::ReadOnly), "production stylesheet unavailable");
            app.setStyleSheet(QString::fromUtf8(style.readAll()));
            schedulingSettings();
            std::cout << "Native scheduling controls passed\n";
            return 0;
        }
        if (app.arguments().contains("--ndi-status-only")) {
            QFile style(":/styles/light.qss");
            require(style.open(QIODevice::ReadOnly), "production stylesheet unavailable");
            app.setStyleSheet(QString::fromUtf8(style.readAll()));
            ndiEditorSources();
            liveNdiStatus();
            std::cout << "NDI status live loopback passed\n";
            return 0;
        }
        presentation();
        waveformFloatReplay();
        timedWaveNavigation();
        widgetTimingEvidence();
        widgetFrameTimingTrace();
        if (app.arguments().contains("--presentation-only")) {
            std::cout << "V2 widget presentation and per-module timing evidence passed\n";
            return 0;
        }
        iconIdentity();
        cli();
        schedulingSettings();
        settingsAndLocking();
        ndiEditorSources();
        liveNdiStatus();
        liveLifecycle();
        std::cout << "V2 icon identity, CLI, profile persistence, stop locking, consumer "
                     "presentation and live lifecycle passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
