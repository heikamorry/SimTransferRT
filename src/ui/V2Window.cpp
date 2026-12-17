#include "ui/V2Window.h"
#ifdef SIM_MODEL_PREVIEW
#include "model/PreviewPanel.h"
#include "ui/BxPreviewQueue.h"
#endif
#include "ui/MedicalBackdrop.h"
#include "ui/NdiStatusPanel.h"
#include "ui/SchedulingDialog.h"
#include "ui/WaveView.h"
#include "sources/EpReplayChunk.h"
#include "v2/Runner.h"
#include "v2/Receiver.h"
#include "v2/ReceiveLoop.h"
#include "core/SamplingClock.h"
#include "core/Diagnostics.h"
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEvent>
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHash>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardPaths>
#include <QStyle>
#include <QSplitter>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include "network/AsioReceiverSocket.h"
#include "network/AsioUdpTransport.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <thread>
#include <chrono>
#include <deque>

namespace rt {
namespace {
std::uint32_t parseIpv4(const QString &text) {
    const auto parts = text.split('.');
    if (parts.size() != 4)
        throw std::invalid_argument("IPv4 address required");
    std::uint32_t value = 0;
    for (const auto &part : parts) {
        bool ok = false;
        const auto number = part.toUInt(&ok);
        if (!ok || number > 255)
            throw std::invalid_argument("IPv4 address required");
        value = (value << 8) | number;
    }
    return value;
}

QString formatIpv4(std::uint32_t value) {
    return QStringLiteral("%1.%2.%3.%4")
        .arg((value >> 24) & 255)
        .arg((value >> 16) & 255)
        .arg((value >> 8) & 255)
        .arg(value & 255);
}

QString text(const QJsonValue &v) {
    if (v.isString())
        return v.toString();
    if (v.isUndefined() || v.isNull())
        return QStringLiteral("未检测");
    if (v.isDouble())
        return QString::number(v.toDouble(), 'g', 14);
    if (v.isBool())
        return v.toBool() ? QStringLiteral("是") : QStringLiteral("否");
    return QString::fromUtf8(
        QJsonDocument(v.isArray() ? QJsonDocument(v.toArray()) : QJsonDocument(v.toObject()))
            .toJson(QJsonDocument::Compact));
}

QString bxComponents(const QJsonValue &v) {
    // 显示保留七位有效数字，避免二进制浮点的长十进制尾数挤占工具表。
    // 接收与导出继续使用未经显示格式化的数值。
    if (!v.isArray())
        return text(v);
    QString result;
    result.reserve(48);
    for (const auto component : v.toArray()) {
        if (!result.isEmpty())
            result += QStringLiteral(", ");
        result += QString::number(component.toDouble(), 'g', 7);
    }
    return result;
}

QLineEdit *line(const QString &value, const char *name) {
    auto *v = new QLineEdit(value);
    v->setObjectName(name);
    return v;
}

QSpinBox *spin(int lo, int hi, int value, const char *name) {
    auto *s = new QSpinBox;
    s->setRange(lo, hi);
    s->setValue(value);
    s->setObjectName(name);
    return s;
}

QString verdict(const QString &s) {
    if (s == "running")
        return QStringLiteral("进行中");
    if (s == "pass")
        return QStringLiteral("通过");
    if (s == "fail")
        return QStringLiteral("失败");
    return QStringLiteral("未检测");
}

QTableWidget *table(const QStringList &labels, const char *name) {
    auto *t = new QTableWidget(0, labels.size());
    t->setObjectName(name);
    t->setHorizontalHeaderLabels(labels);
    t->verticalHeader()->hide();
    t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    t->setAlternatingRowColors(true);
    t->setWordWrap(true);
    t->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    t->horizontalHeader()->setStretchLastSection(true);
    return t;
}

void cell(QTableWidget *t, int r, int c, const QString &s) {
    if (auto *item = t->item(r, c)) {
        if (item->text() != s)
            item->setText(s);
    } else {
        item = new QTableWidgetItem(s);
        item->setFlags(item->flags() & ~Qt::ItemIsEditable);
        t->setItem(r, c, item);
    }
}

// 接收线程将协议统计和视图资料交给 GUI。会话代号用于在重启接收后识别已经过期的界面消息。
struct ReceiverUpdate {
    v2::ReceiverSnapshot snapshot;
    QString bindAddress;
    QString peerAddress;
    QString backend;
    quint16 port = 0;
    quint16 peerPort = 0;
    std::uint64_t generation = 0;
    std::uint64_t observedUs = 0;
    std::uint64_t rejectedSources = 0;
    std::uint64_t feedbackErrors = 0;
    v2::ReceiveLoopStats loop;
    bool final = false;
};

class WidgetFramesReady final : public QEvent {
  public:
    static QEvent::Type eventType() {
        static const auto type = static_cast<QEvent::Type>(QEvent::registerEventType());
        return type;
    }
    WidgetFramesReady(std::uint64_t generation, std::shared_ptr<ui::WidgetWakeTiming> wake)
        : QEvent(eventType()), generation(generation), wake(std::move(wake)) {}
    const std::uint64_t generation;
    const std::shared_ptr<ui::WidgetWakeTiming> wake;
};

using GuiReceiverSocket = AsioReceiverSocket;

// 上半页保留原先接收工作区的全部可用高度。下方的示波器可滚动到达，
// 窗口放大时新增的空间仍归工作区中的三维模型。
class ReceiveScrollArea final : public QScrollArea {
  public:
    void retainTrackingWorkspace(QWidget *workspace) {
        tracking_ = workspace;
        updateTrackingHeight();
    }

  protected:
    void resizeEvent(QResizeEvent *event) override {
        QScrollArea::resizeEvent(event);
        updateTrackingHeight();
    }

  private:
    void updateTrackingHeight() {
        // 有数据后的多行摘要会改变 Qt 的 heightForWidth/sizeHint。
        // 此区域的高度始终取实际可见页，不能由数据文本或当前工具数反推。
        const int pageHeight = viewport()->height();
        if (tracking_ && pageHeight > 0)
            tracking_->setFixedHeight(pageHeight);
    }
    QWidget *tracking_ = nullptr;
};

inline v2::Session::TransportFactory guiTransportFactory() {
    // 界面收发固定使用 Boost.Asio。本工厂负责构造发送后端，V2 界面不需要 Qt 网络套接字。
    return [] {
        return makeAsioUdpTransport(true);
    };
}

QString routeKey(const v2::Config &c) {
    return QString::fromStdString(c.bindIp) + "/" + QString::fromStdString(c.targetIp) + ":" +
           QString::number(c.targetPort);
}

// 将工具状态、毫米坐标、四元数和设备帧号整理为 GUI 模型，保留缺失、禁用及端口状态异常之间的区别。
QJsonObject ndiDisplay(const aurora::Reply &reply,
                       const std::optional<v2::NdiFrameStatus> &status) {
    QJsonArray rows;
    for (const auto &tool : reply.tools) {
        QString state = QStringLiteral("disabled");
        if (tool.status == aurora::HandleStatus::Missing)
            state = "missing";
        if (tool.status == aurora::HandleStatus::Valid)
            state = tool.transformUsable() ? "valid" : "invalid status";
        QJsonArray position;
        QJsonArray quaternion;
        for (auto value : tool.positionMm)
            position.append(value);
        for (auto value : tool.quaternion)
            quaternion.append(value);
        QJsonObject row{{"handle", tool.handle},
                        {"state", state},
                        {"position", position},
                        {"quaternion", quaternion},
                        {"quality", tool.quality},
                        {"port_status", static_cast<qint64>(tool.portStatus)},
                        {"source_frame", static_cast<qint64>(tool.frameNumber)}};
        QJsonArray values;
        const v2::NdiToolStatus *bound = nullptr;
        if (status) {
            const auto it = status->tools.find(tool.handle);
            if (it != status->tools.end()) {
                bound = &it->second;
                row["role"] = int(bound->role);
            } else if (status->legacy) {
                const auto &roles = status->legacy->roles;
                const auto legacyRole = roles.find(tool.handle);
                if (legacyRole != roles.end())
                    row["role"] = int(legacyRole->second);
            }
        }
        for (std::size_t i = 0; i < v2::NdiStatusFields.size(); ++i)
            values.append(bound && bound->values[i] ? QJsonValue(int(*bound->values[i]))
                                                    : QJsonValue(QJsonValue::Null));
        row["status_values"] = values;
        rows.append(row);
    }
    QJsonObject view{{"tools", rows}};
    if (status && status->legacy) {
        QJsonArray values;
        for (const auto code : status->legacy->values)
            values.append(code);
        view["status_values"] = values;
    } else if (status) {
        view["status_scope"] = QStringLiteral("per_tool");
    }
    return view;
}

// JSON 用 null 表示缺失或不适用，表格显示为 NaN。合法的 0 保留其枚举含义。
QString statusValue(std::size_t i, const QJsonValue &value) {
    if (value.isNull() || value.isUndefined())
        return QStringLiteral("NaN");
    const int code = value.toInt(-1);
    static const auto labels = [] {
        std::array<std::array<QString, 4>, v2::NdiStatusFields.size()> result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            const auto &choices = v2::NdiStatusFields[i].choices;
            for (std::size_t j = 0; j < choices.size() && choices[j]; ++j)
                result[i][j] = QStringLiteral("%1 · %2")
                                   .arg(j, 2, 16, QChar('0'))
                                   .arg(QString::fromUtf8(choices[j]));
        }
        return result;
    }();
    if (code < 0 || code >= int(labels[i].size()) || labels[i][code].isEmpty())
        return QStringLiteral("未知值");
    return labels[i][code];
}

QJsonObject displayReport(const ReceiverUpdate &update, QJsonObject view) {
    const auto &snapshot = update.snapshot;
    for (unsigned i = 0; i < 2; ++i) {
        const auto key = i == 0 ? "ndi" : "ep";
        const auto &latest = snapshot.latest[i];
        auto item = view[key].toObject();
        // 统计快照可能早于最近已经呈现到控件的帧，合并报告时须保留两种观测各自的进度。
        if (update.final || !item.contains("frame_id") ||
            (latest.frame && latest.frame->frameId == item["frame_id"].toInteger()))
            item["stale"] = latest.stale || update.final;
        view[key] = item;
    }
    QJsonObject status;
    if (snapshot.hasStatus) {
        status["sequence"] = static_cast<qint64>(snapshot.status.sequence);
        status["text"] =
            QString::fromUtf8(reinterpret_cast<const char *>(snapshot.status.payload.data()),
                              static_cast<qsizetype>(snapshot.status.payload.size()));
    }
    view["status"] = status;
    view["stopped"] = update.final;
    const bool associated = snapshot.associationAvailable && !update.final;
    view["association_available"] = associated;
    if (associated)
        view["association_delta_us"] = static_cast<qint64>(snapshot.nearestTimestampDeltaUs);
    else
        view.remove("association_delta_us");
    const auto endpoint = update.peerPort
                              ? update.peerAddress + ":" + QString::number(update.peerPort)
                              : QStringLiteral("尚未收到合法报文");
    return {{"display", view},
            {"receiver_generation", static_cast<qint64>(update.generation)},
            {"source_endpoint", endpoint},
            {"receiver_port", update.port},
            {"receiver_bind", update.bindAddress},
            {"observed_host_us", QString::number(update.observedUs)},
            {"source_rejected", static_cast<qint64>(update.rejectedSources)},
            {"feedback_send_errors", static_cast<qint64>(update.feedbackErrors)},
            {"receive_loop",
             QJsonObject{{"extra_batches", static_cast<qint64>(update.loop.extraBatches)},
                         {"extra_datagrams", static_cast<qint64>(update.loop.extraDatagrams)},
                         {"forced_timer_polls", static_cast<qint64>(update.loop.forcedTimerPolls)},
                         {"nack_batches_socket_readable",
                          static_cast<qint64>(update.loop.nackBatchesReadable)},
                         {"nack_batches_socket_not_readable",
                          static_cast<qint64>(update.loop.nackBatchesNotReadable)},
                         {"nack_batches_socket_readability_unknown",
                          static_cast<qint64>(update.loop.nackBatchesReadabilityUnknown)}}},
            {"final", update.final}};
}

} // 匿名命名空间结束

struct V2Window::Impl {
    V2WindowRunOptions options;
    v2::Session session{guiTransportFactory()};
    QComboBox *profile = nullptr;
    QWidget *configBox = nullptr;
    ui::NdiStatusPanel *ndiStatusPanel = nullptr;
    QLineEdit *target = nullptr;
    QLineEdit *bind = nullptr;
    QLineEdit *ndiFile = nullptr;
    QLineEdit *epFile = nullptr;
    QLineEdit *receiverBind = nullptr;
    QLineEdit *statusBody = nullptr;
    QSpinBox *port = nullptr;
    QSpinBox *commandPort = nullptr;
    QSpinBox *epSourceRate = nullptr;
    QSpinBox *tools = nullptr;
    QSpinBox *ndiHandoffGuard = nullptr;
    QSpinBox *duration = nullptr;
    QSpinBox *pathLimit = nullptr;
    QSpinBox *receiverPort = nullptr;
    QCheckBox *ndiOn = nullptr;
    QCheckBox *epOn = nullptr;
    QCheckBox *overload = nullptr;
    QPushButton *start = nullptr;
    QPushButton *stop = nullptr;
    QPushButton *schedulingButton = nullptr;
    QLabel *schedulingStatus = nullptr;
    v2::SchedulingOptions scheduling;
    QPushButton *receive = nullptr;
    QPushButton *post = nullptr;
    QLabel *budget = nullptr;
    QLabel *runState = nullptr;
    QLabel *receiveState = nullptr;
    QLabel *epState = nullptr;
    QLabel *statusState = nullptr;
    QLabel *association = nullptr;
    QPlainTextEdit *log = nullptr;
    QTableWidget *senderStats = nullptr;
    QTableWidget *acceptance = nullptr;
    QTableWidget *toolsTable = nullptr;
    QLabel *ndiStatusSummary = nullptr;
    ui::WaveView *wave = nullptr;
    QSpinBox *epSampleRate = nullptr;
    int rawSampleRate = 2000;
    bool timedWaveControls = false;
    QComboBox *epScale = nullptr;
    QComboBox *epTimeView = nullptr;
    QTimer timer;
    QJsonObject senderReport;
    QJsonObject receiverReport;
    QJsonObject receiverBaseline;
    QString autoPortKey;
    quint16 previousSourcePort = 0;
    bool reusingAutoPort = false;
    QString baselineRun;
    v2::Config baselineConfig;
    std::uint64_t receiverGeneration = 0;
    std::uint64_t baselineGeneration = 0;
    bool baselineReady = false;
    bool archivePending = false;
    std::uint64_t archiveDueUs = 0;
    QJsonObject lastDisplay;
    std::uint64_t lastSenderPollUs = 0;
    StageProfile senderRefresh;
    StageProfile receiverRefresh;
    StageProfile receiverSnapshot;
    StageProfile receiverPresentation;
    StageProfile previewLog;
    StageProfile previewRequest;
    std::array<std::uint64_t, 2> displayedFrames{};
    std::array<std::uint64_t, 2> displayMaxDelayUs{};
    struct DisplayEndpoint {
        std::uint32_t frameId{};
        std::uint64_t completed{}, updated{};
        int tab{};
        bool visible{}, minimized{};
    };
    std::array<DisplayEndpoint, 2> displayPeak{};
    QTabWidget *tabs = nullptr;
    std::array<std::uint64_t, 2> displayMaxWaitUs{};
    std::array<std::uint64_t, 2> displayMaxApplyUs{};
    std::array<std::uint64_t, 2> displayLate{};
    std::array<ui::WidgetFrameTiming, 2> worstWidgetFrame{};
    std::array<std::uint32_t, 2> displayedIds{};
    std::array<bool, 2> haveDisplayed{};
    std::uint32_t nextNdi = 1;
    std::uint32_t nextEp = 1;
    std::uint32_t nextStatus = 1;
    bool sending = false;
    bool finishing = false;
    std::atomic<bool> receiverStop{true};
    std::atomic<bool> receiverRunning{false};
    std::thread receiverWorker;
    std::mutex receiverMutex;
    std::optional<ReceiverUpdate> receiverLatest;

    struct WidgetFrame {
        unsigned module;
        QJsonObject view;
        std::shared_ptr<const Bytes> epPayload;
        bool historical = false;
        std::uint64_t enqueuedUs{};
        unsigned queueDepth{};
        bool inheritedWake{};
    };

    std::deque<WidgetFrame> widgetFrames;
    std::array<std::uint64_t, 2> widgetQueueDrops{};
    bool widgetWakePosted = false;
    std::uint64_t nextWakeSequence = 0;
    std::shared_ptr<ui::WidgetWakeTiming> pendingWidgetWake;
    std::optional<ReceiverUpdate> presentedUpdate;
    QString receiverError;
#ifdef SIM_MODEL_PREVIEW
    model::PreviewPanel *preview = nullptr;
    BxPreviewQueue previewQueue;
#endif
};

V2Window::V2Window(QWidget *parent, V2WindowRunOptions options)
    : QMainWindow(parent), p_(std::make_unique<Impl>()) {
    p_->options = options;
    setWindowTitle(QStringLiteral("SimTransfer RT · V2 多模块传输"));
    setWindowIcon(ui::appIcon());
    QSize initialSize(1480, 960);
    QSize minimumSize(1020, 720);
    if (const auto *display = screen()) {
        // availableGeometry 已去除任务栏，再给原生标题栏和可拖动的窗口边缘留空间。
        const int title = std::max(28, style()->pixelMetric(QStyle::PM_TitleBarHeight, nullptr, this));
        const QSize room = (display->availableGeometry().size() - QSize(16, title + 16)).expandedTo(QSize(1, 1));
        initialSize = initialSize.boundedTo(room);
        minimumSize = minimumSize.boundedTo(room);
    }
    setMinimumSize(minimumSize);
    resize(initialSize);
    auto *root = new ui::MedicalBackdrop;
    setCentralWidget(root);
    auto *layout = new QGridLayout(root);
    constexpr int rightMargin = 18;
    layout->setContentsMargins(18, 14, 0, 14);
    layout->setVerticalSpacing(10);
    layout->setHorizontalSpacing(0);
    layout->setColumnMinimumWidth(1, rightMargin);
    layout->setColumnStretch(0, 1);
    layout->addWidget(createHeader(), 0, 0);
    auto *scope =
        new QLabel(QStringLiteral("独立采集准备 → 有界队列 → 统一发送。当前可验证模拟 / "
                                  "回放输入；真实设备采样、共同硬件时钟和物理出线需另行验证。"));
    scope->setObjectName("hint");
    scope->setWordWrap(true);
    layout->addWidget(scope, 1, 0);
    auto *tabs = new QTabWidget;
    p_->tabs = tabs;
    auto *tabRow = new QHBoxLayout;
    tabRow->setContentsMargins(0, 0, rightMargin, 0);
    tabRow->addWidget(tabs);
    layout->addLayout(tabRow, 2, 0, 1, 2);
    layout->setRowStretch(2, 1);
    tabs->addTab(createSendPage(), QStringLiteral("发送与网络"));
    auto *receivePage = createReceivePage();
    tabs->addTab(receivePage, QStringLiteral("接收与显示"));
    auto *reportPage = createReportPage();
    tabs->addTab(reportPage, QStringLiteral("逐项验收"));
    // 新增滚动条使用窗口原有的右边距，避免侵占历史模型视口的宽度。
    auto *receiveScroll = static_cast<QScrollArea *>(receivePage);
    auto syncGutter = [tabs, tabRow, receiveScroll] {
        auto *bar = receiveScroll->verticalScrollBar();
        const bool occupied = tabs->currentWidget() == receiveScroll && bar->maximum() > bar->minimum();
        tabRow->setContentsMargins(0, 0, occupied ? std::max(0, 18 - bar->sizeHint().width()) : 18, 0);
    };
    connect(tabs, &QTabWidget::currentChanged, this, syncGutter);
    connect(receiveScroll->verticalScrollBar(), &QScrollBar::rangeChanged, this, syncGutter);
    connect(tabs, &QTabWidget::currentChanged, this, [this, tabs, receivePage, reportPage] {
        if (p_->sending && tabs->currentWidget() != receivePage)
            refreshSender(true);
        else if (tabs->currentWidget() == reportPage)
            p_->acceptance->resizeRowsToContents();
    });
    layout->addWidget(createLogCard(), 3, 0);
    initializeControls();
}

QWidget *V2Window::createHeader() {
    auto *header = new QFrame;
    header->setObjectName("headerCard");
    auto *hl = new QHBoxLayout(header);
    hl->setContentsMargins(16, 10, 16, 10);
    hl->setSpacing(12);
    auto *mark = new QLabel;
    mark->setPixmap(ui::medicalMark(40));
    mark->setFixedSize(40, 40);
    hl->addWidget(mark);
    auto *titles = new QVBoxLayout;
    titles->setSpacing(1);
    auto *title = new QLabel(QStringLiteral("SimTransfer RT · V2"));
    title->setObjectName("brand");
    titles->addWidget(title);
    auto *subtitle = new QLabel(QStringLiteral("多模块 UDP 传输模拟器 · 医疗设备数据链路验证台"));
    subtitle->setObjectName("subtitle");
    titles->addWidget(subtitle);
    hl->addLayout(titles);
    hl->addWidget(new ui::MedicalWatermark(header), 1);
    auto *badge = new QLabel(QStringLiteral("模拟数据 · 非临床用途"));
    badge->setObjectName("badge");
    hl->addWidget(badge);
    return header;
}

QWidget *V2Window::createSendPage() {
    auto *scroll = new QScrollArea;
    scroll->setObjectName("v2SendScroll");
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *sendPage = new QWidget;
    auto *sendLayout = new QVBoxLayout(sendPage);
    sendLayout->setSizeConstraint(QLayout::SetMinimumSize);
    sendLayout->setContentsMargins(0, 8, 0, 0);
    sendLayout->setSpacing(9);
    p_->configBox = new QFrame;
    p_->configBox->setObjectName("card");
    auto *grid = new QHBoxLayout(p_->configBox);
    grid->setContentsMargins(16, 12, 16, 12);
    grid->setSpacing(18);
    auto *left = new QFormLayout;
    auto *right = new QFormLayout;
    left->setSpacing(7);
    right->setSpacing(7);
    left->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    right->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    grid->addLayout(left, 3);
    grid->addLayout(right, 4);
    // 工作区高度不足时滚动内容。表单按自然高度排列，避免 Qt 强行压缩行间距使控件互相覆盖。
    auto *panelHost = new QWidget;
    panelHost->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto *panels = new QHBoxLayout(panelHost);
    panels->setContentsMargins(0, 0, 0, 0);
    panels->setSpacing(9);
    panels->addWidget(p_->configBox, 7);
    p_->ndiStatusPanel = new ui::NdiStatusPanel;
    panels->addWidget(p_->ndiStatusPanel, 3);
    sendLayout->addWidget(panelHost);
    p_->profile = new QComboBox;
    p_->profile->setObjectName("v2NetworkProfile");
    p_->profile->addItem(QStringLiteral("100Mbps（备选）"), 100);
    p_->profile->addItem(QStringLiteral("1GbE（推荐）"), 1000);
    p_->profile->addItem(QStringLiteral("2.5GbE（备选）"), 2500);
    left->addRow(QStringLiteral("网络档位"), p_->profile);
    QSettings settings;
    p_->target = line(settings.value("v2/target", "127.0.0.1").toString(), "v2Target");
    left->addRow(QStringLiteral("目标 IPv4"), p_->target);
    p_->bind = line(settings.value("v2/bind", "127.0.0.1").toString(), "v2Bind");
    left->addRow(QStringLiteral("绑定 IPv4"), p_->bind);
    p_->port = spin(1, 65535, settings.value("v2/port", 5650).toInt(), "v2TargetPort");
    left->addRow(QStringLiteral("数据端口"), p_->port);
    p_->commandPort =
        spin(0, 65535, settings.value("v2/commandPort", 5500).toInt(), "v2CommandPort");
    left->addRow(QStringLiteral("反馈端口（0 为自动）"), p_->commandPort);
    p_->pathLimit = spin(0, 1000000, 0, "v2PathLimit");
    p_->pathLimit->setSpecialValueText(QStringLiteral("未知"));
    left->addRow(QStringLiteral("已知路径上限（Mbps）"), p_->pathLimit);
    p_->duration = spin(0, 86400, 0, "v2Duration");
    p_->duration->setSpecialValueText(QStringLiteral("持续运行"));
    left->addRow(QStringLiteral("时长（秒）"), p_->duration);
    p_->ndiOn = new QCheckBox(QStringLiteral("启用 NDI · 模拟 60Hz / 回放"));
    p_->ndiOn->setChecked(true);
    right->addRow(p_->ndiOn);
    p_->tools = spin(0, 255, 4, "v2NdiTools");
    right->addRow(QStringLiteral("模拟工具数（非设备能力）"), p_->tools);
    p_->ndiHandoffGuard = spin(0, 400, v2::Config{}.ndiHandoffGuardUs, "v2NdiHandoffGuard");
    p_->ndiHandoffGuard->setSpecialValueText(QStringLiteral("关闭"));
    p_->ndiHandoffGuard->setToolTip(QStringLiteral("在预计 NDI 帧就绪前短时轮询，增加发送线程 CPU 用量。"));
    right->addRow(QStringLiteral("NDI 交接提前量（µs）"), p_->ndiHandoffGuard);
    p_->ndiFile = line({}, "v2NdiReplay");
    auto *ndiBrowse = new QPushButton(QStringLiteral("选择 BX"));
    auto *nr = new QHBoxLayout;
    nr->addWidget(p_->ndiFile);
    nr->addWidget(ndiBrowse);
    right->addRow(QStringLiteral("NDI 回放（空为模拟）"), nr);
    p_->epOn = new QCheckBox(QStringLiteral("启用电生理 · 每秒最多 50 帧"));
    p_->epOn->setChecked(true);
    right->addRow(p_->epOn);
    p_->epFile = line({}, "v2EpReplay");
    p_->epFile->setToolTip(QStringLiteral("单通道波形文件：无文件头，小端 float32，每个采样值的单位为 mV。"));
    auto *epBrowse = new QPushButton(QStringLiteral("选择数据"));
    auto *er = new QHBoxLayout;
    er->addWidget(p_->epFile);
    er->addWidget(epBrowse);
    right->addRow(QStringLiteral("电生理回放（空为模拟）"), er);
    p_->epSourceRate = spin(1, ep::MaxSampleRateHz, v2::Config{}.epSimulationSampleRateHz, "v2EpReplayRate");
    p_->epSourceRate->setSuffix(QStringLiteral(" Hz"));
    p_->epSourceRate->setToolTip(QStringLiteral("模拟时按此速率循环读取内置波形。回放时填写文件的采样率，设为 0 可整帧回放。"));
    right->addRow(QStringLiteral("电生理采样率"), p_->epSourceRate);
    p_->overload = new QCheckBox(QStringLiteral("显式过载测试（容量不足仍运行，验收不放宽）"));
    right->addRow(p_->overload);
    p_->budget = new QLabel;
    p_->budget->setObjectName("v2Budget");
    p_->budget->setWordWrap(true);
    sendLayout->addWidget(p_->budget);
    auto *actions = new QHBoxLayout;
    p_->start = new QPushButton(QStringLiteral("开始 V2 发送"));
    p_->start->setObjectName("v2Start");
    p_->start->setMinimumSize(148, 36);
    p_->stop = new QPushButton(QStringLiteral("停止"));
    p_->stop->setMinimumHeight(36);
    p_->stop->setObjectName("v2Stop");
    p_->stop->setEnabled(false);
    actions->addWidget(p_->start);
    actions->addWidget(p_->stop);
    p_->schedulingButton = new QPushButton(QStringLiteral("采样与调度…"));
    p_->schedulingButton->setObjectName("v2Scheduling");
    p_->schedulingButton->setMinimumHeight(36);
    actions->addWidget(p_->schedulingButton);
    p_->runState = new QLabel(QStringLiteral("就绪"));
    actions->addWidget(p_->runState);
    p_->schedulingStatus = new QLabel;
    p_->schedulingStatus->setObjectName("v2SchedulingStatus");
    p_->schedulingStatus->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    p_->schedulingStatus->setWordWrap(true);
    actions->addWidget(p_->schedulingStatus, 1);
    connect(p_->schedulingButton, &QPushButton::clicked, this, [this] {
        auto *dialog = new ui::SchedulingDialog(this, p_->scheduling);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        connect(dialog, &QDialog::accepted, this, [this, dialog] {
            if (p_->sending)
                return;
            const auto s = dialog->options();
            p_->scheduling = s;
            const auto cpu = s.cpu == v2::CpuMode::Manual ? QStringLiteral("手动选核") :
                             s.cpu == v2::CpuMode::System ? QStringLiteral("系统调度") :
                                                           QStringLiteral("自动选核");
            const auto lead = s.lead == v2::LeadMode::Fixed ? QStringLiteral("固定余量") :
                                                           QStringLiteral("自适应余量");
            p_->schedulingStatus->setText(QStringLiteral("下次发送 · %1 · %2").arg(cpu, lead));
            p_->schedulingStatus->setToolTip({});
        });
        dialog->open();
    });
    sendLayout->addLayout(actions);
    auto *statusRow = new QHBoxLayout;
    p_->statusBody = line(QStringLiteral("ready"), "v2StatusBody");
    p_->statusBody->setMaxLength(1444);
    p_->statusBody->setAccessibleName(QStringLiteral("独立 STATUS 报文内容"));
    p_->post = new QPushButton(QStringLiteral("发送独立 STATUS 报文"));
    p_->post->setToolTip(QStringLiteral("此报文独立发送。逐帧状态在右侧 NDI 面板设置。"));
    p_->post->setEnabled(false);
    statusRow->addWidget(p_->statusBody);
    statusRow->addWidget(p_->post);
    sendLayout->addLayout(statusRow);
    p_->senderStats =
        table({QStringLiteral("模块"), QStringLiteral("已构建"), QStringLiteral("完整首发"),
               QStringLiteral("跳采"), QStringLiteral("首发超期"), QStringLiteral("补发包"),
               QStringLiteral("首发最大耗时 μs"), QStringLiteral("入槽拒收帧")},
              "v2SenderStats");
    p_->senderStats->setMinimumHeight(102);
    sendLayout->addWidget(p_->senderStats, 1);
    connect(ndiBrowse, &QPushButton::clicked, this, [this] {
        const auto f =
            QFileDialog::getOpenFileName(this, QStringLiteral("选择一次完整 Aurora BX 回复"));
        if (!f.isEmpty())
            p_->ndiFile->setText(f);
    });
    connect(epBrowse, &QPushButton::clicked, this, [this] {
        const auto f = QFileDialog::getOpenFileName(this, QStringLiteral("选择电生理帧数据"));
        if (!f.isEmpty())
            p_->epFile->setText(f);
    });
    scroll->setWidget(sendPage);
    sendPage->setAutoFillBackground(false);
    scroll->viewport()->setAutoFillBackground(false);
    return scroll;
}

QWidget *V2Window::createReceivePage() {
    QSettings settings;
    auto *scroll = new ReceiveScrollArea;
    scroll->setObjectName("v2ReceiveScroll");
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *receivePage = new QWidget;
    auto *pageLayout = new QVBoxLayout(receivePage);
    pageLayout->setSizeConstraint(QLayout::SetMinimumSize);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    pageLayout->setSpacing(8);
    auto *tracking = new QWidget;
    tracking->setObjectName("v2TrackingWorkspace");
    auto *rl = new QVBoxLayout(tracking);
    rl->setContentsMargins(0, 8, 0, 0);
    rl->setSpacing(8);
    pageLayout->addWidget(tracking, 1);
    auto *rxControls = new QHBoxLayout;
    rxControls->setSpacing(8);
    p_->receiverBind = line("127.0.0.1", "v2ReceiverBind");
    p_->receiverPort = spin(1, 65535, 5650, "v2ReceiverPort");
    p_->receive = new QPushButton(QStringLiteral("启动接收"));
    p_->receive->setObjectName("v2Receive");
    rxControls->addWidget(new QLabel(QStringLiteral("绑定地址")));
    rxControls->addWidget(p_->receiverBind, 1);
    rxControls->addWidget(p_->receiverPort);
    rxControls->addWidget(p_->receive);
    rl->addLayout(rxControls);
    p_->receiveState = new QLabel(
        QStringLiteral("接收未启动。重启会清空本地会话；请与发送端协调并换用新端口隔离旧报文。"));
    p_->receiveState->setObjectName("muted");
    p_->receiveState->setWordWrap(true);
    rl->addWidget(p_->receiveState);
    // 此摘要使用旧版紧凑字节预览所在的行（原内容高 56px）。不在模型上方另插工具条。
    auto *statusStrip = new QFrame;
    statusStrip->setObjectName("card");
    statusStrip->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto *stripLayout = new QVBoxLayout(statusStrip);
    stripLayout->setContentsMargins(12, 7, 12, 8);
    auto *stripContent = new QWidget;
    stripContent->setFixedHeight(56);
    stripLayout->addWidget(stripContent);
    auto *ndiHead = new QHBoxLayout(stripContent);
    ndiHead->setContentsMargins(0, 0, 0, 0);
    auto *ndiTitle = new QLabel(QStringLiteral("NDI 工具"));
    ndiTitle->setObjectName("sectionTitle");
    ndiHead->addWidget(ndiTitle);
    auto *columns = new QComboBox;
    columns->setObjectName("v2NdiColumns");
    columns->setAccessibleName(QStringLiteral("NDI 工具表显示列"));
    columns->addItems(
        {QStringLiteral("工具与位姿"), QStringLiteral("工具状态"), QStringLiteral("全部字段")});
    columns->setCurrentIndex(2);
    ndiHead->addWidget(columns);
    p_->ndiStatusSummary = new QLabel(QStringLiteral("等待 NDI 帧"));
    p_->ndiStatusSummary->setObjectName("v2NdiStatusSummary");
    p_->ndiStatusSummary->setWordWrap(true);
    p_->ndiStatusSummary->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    ndiHead->addWidget(p_->ndiStatusSummary, 1);
    auto *toWave = new QPushButton(QStringLiteral("查看电生理波形 ↓"));
    toWave->setObjectName("v2ShowWave");
    ndiHead->addWidget(toWave);

    QStringList headers{QStringLiteral("句柄"),
                        QStringLiteral("追踪状态"),
                        QStringLiteral("位置 x/y/z（mm）"),
                        QStringLiteral("四元数 w/x/y/z"),
                        QStringLiteral("质量指标"),
                        QStringLiteral("端口状态"),
                        QStringLiteral("设备帧号"),
                        QStringLiteral("导管角色"),
                        QStringLiteral("导管识别"),
                        QStringLiteral("鞘管状态")};
    for (const auto &field : v2::NdiStatusFields)
        headers << QString::fromUtf8(field.name);
    p_->toolsTable = table(headers, "v2NdiToolsTable");
    p_->toolsTable->setMinimumHeight(108);
    p_->toolsTable->setAccessibleName(QStringLiteral("NDI 工具、位姿与逐工具状态，只读"));
    p_->toolsTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    p_->toolsTable->setWordWrap(false);
    p_->toolsTable->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    p_->toolsTable->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    p_->toolsTable->horizontalHeader()->setStretchLastSection(false);
#ifdef SIM_MODEL_PREVIEW
    auto *models = new QSplitter(Qt::Horizontal, tracking);
    models->setObjectName("localModelSplitter");
    models->setChildrenCollapsible(false);
    p_->toolsTable->setMinimumWidth(220);
    models->addWidget(p_->toolsTable);
    p_->preview = new model::PreviewPanel(models);
    models->addWidget(p_->preview);
    connect(p_->preview, &model::PreviewPanel::localActionStarted, this, [this] {
        std::lock_guard<std::mutex> lock(p_->receiverMutex);
        p_->previewQueue.localActionStarted();
    });
    connect(p_->preview, &model::PreviewPanel::bxObjectFinished, this,
            [this](bool ok, const QString &detail) {
                p_->log->appendPlainText(ok ? QStringLiteral("BX 解码完成，点云已显示：") + detail
                                            : QStringLiteral("传输完成，但 BX 预览未完成：") +
                                                  detail);
            });
    models->setStretchFactor(0, 2);
    models->setStretchFactor(1, 3);
    models->setSizes({430, 750});
    models->restoreState(settings.value("models/splitter").toByteArray());
    connect(models, &QSplitter::splitterMoved, models, [models] {
        QSettings().setValue("models/splitter", models->saveState());
    });
    auto *restoreSplit = new QPushButton(QStringLiteral("还原分栏"));
    restoreSplit->setObjectName("v2RestorePreviewSplit");
    restoreSplit->setToolTip(QStringLiteral("恢复 NDI 表格与三维预览的原始宽度比例，保留当前模型视角。"));
    ndiHead->insertWidget(ndiHead->indexOf(toWave), restoreSplit);
    connect(restoreSplit, &QPushButton::clicked, models, [models] {
        models->setSizes({430, 750});
        QSettings().remove("models/splitter");
    });
    rl->addWidget(models, 1);
#else
    rl->addWidget(p_->toolsTable, 1);
#endif
    rl->addWidget(statusStrip);
    // 坐标每帧都可能变化。固定列宽可避免根据单元格内容反复测量所有工具行。
    p_->toolsTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    const std::array<int, 10> toolColumnWidths{52, 82, 174, 202, 86, 92, 90, 76, 96, 104};
    for (int i = 0; i < static_cast<int>(toolColumnWidths.size()); ++i)
        p_->toolsTable->setColumnWidth(i, toolColumnWidths[i]);
    for (int i = 10; i < headers.size(); ++i)
        p_->toolsTable->setColumnWidth(
            i, std::max(108, p_->toolsTable->fontMetrics().horizontalAdvance(headers[i]) + 22));
    auto *header = p_->toolsTable->horizontalHeader();
    const std::array<int, 10> toolColumnOrder{0, 7, 2, 3, 1, 8, 9, 4, 5, 6};
    for (int i = 0; i < int(toolColumnOrder.size()); ++i)
        header->moveSection(header->visualIndex(toolColumnOrder[i]), i);
    auto showColumns = [this](int mode) {
        auto *t = p_->toolsTable;
        for (int i = 1; i < t->columnCount(); ++i)
            t->setColumnHidden(i, mode == 0 ? i >= 10 : mode == 1 ? (i < 10 && i != 7) : false);
        t->horizontalScrollBar()->setValue(0);
    };
    connect(columns, &QComboBox::currentIndexChanged, this, showColumns);
    showColumns(columns->currentIndex());
    p_->epState = new QLabel(QStringLiteral("电生理尚未收到"));
    p_->epState->setObjectName("v2EpState");
    p_->epState->setWordWrap(true);
    p_->wave = new ui::WaveView;
    auto *waveCard = new QFrame;
    waveCard->setObjectName("card");
    auto *waveLayout = new QVBoxLayout(waveCard);
    waveLayout->setContentsMargins(12, 7, 12, 8);
    auto *waveHead = new QHBoxLayout;
    auto *waveTitle = new QLabel(QStringLiteral("电生理波形"));
    waveTitle->setObjectName("sectionTitle");
    waveHead->addWidget(waveTitle);
    waveHead->addWidget(p_->epState, 1);
    waveHead->addWidget(new QLabel(QStringLiteral("采样率")));
    p_->epSampleRate = spin(1, 1000000, 2000, "v2EpSampleRate");
    p_->epSampleRate->setSuffix(QStringLiteral(" Hz"));
    p_->epSampleRate->setToolTip(QStringLiteral("原始文件不含采样率。请填写每秒采样点数，用于计算横轴时间。"));
    waveHead->addWidget(p_->epSampleRate);
    waveHead->addWidget(new QLabel(QStringLiteral("基准刻度")));
    p_->epScale = new QComboBox;
    p_->epScale->setObjectName("v2EpScale");
    for (double step : {0.01, 0.025, 0.05, 0.1, 0.2, 0.5, 1.0, 2.0, 5.0})
        p_->epScale->addItem(QStringLiteral("%1 mV/格").arg(step), step);
    p_->epScale->setCurrentIndex(p_->epScale->findData(0.1));
    waveHead->addWidget(p_->epScale);
    waveHead->addWidget(new QLabel(QStringLiteral("横轴")));
    p_->epTimeView = new QComboBox;
    p_->epTimeView->setObjectName("v2EpTimeView");
    p_->epTimeView->addItem(QStringLiteral("整帧展开"), true);
    p_->epTimeView->addItem(QStringLiteral("等比方格"), false);
    waveHead->addWidget(p_->epTimeView);
    connect(p_->epTimeView, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (p_->wave->isTimedReplay())
            p_->wave->setStreamOverview(index == 1);
        else
            p_->wave->setFitFrame(index == 0);
    });
    connect(p_->epSampleRate, &QSpinBox::valueChanged, this, [this](int rate) {
        p_->rawSampleRate = rate;
        p_->wave->setSampleRateHz(rate);
    });
    connect(p_->epScale, &QComboBox::currentIndexChanged, this, [this] {
        p_->wave->setMillivoltsPerDivision(p_->epScale->currentData().toDouble());
    });
    auto *toTracking = new QPushButton(QStringLiteral("返回 NDI ↑"));
    toTracking->setObjectName("v2ShowTracking");
    waveHead->addWidget(toTracking);
    connect(toWave, &QPushButton::clicked, scroll, [scroll, toTracking] {
        scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
        toTracking->setFocus(Qt::ShortcutFocusReason);
    });
    connect(toTracking, &QPushButton::clicked, scroll, [scroll, toWave] {
        scroll->verticalScrollBar()->setValue(0);
        toWave->setFocus(Qt::ShortcutFocusReason);
    });
    waveLayout->addLayout(waveHead);
    waveLayout->addWidget(p_->wave, 1);
    p_->wave->setToolTip(QStringLiteral("滚轮缩放，按住左键拖动时间和电压轴，双击恢复默认视野。"));
    pageLayout->addWidget(waveCard, 1);
    p_->statusState = new QLabel(QStringLiteral("状态尚未收到"));
    p_->statusState->setObjectName("v2StatusState");
    p_->statusState->setWordWrap(true);
    p_->association = new QLabel(QStringLiteral("共同硬件时间域未验证；匹配仅作模拟/回放观察"));
    p_->association->setObjectName("muted");
    p_->association->setWordWrap(true);
    auto *rxStatusRow = new QHBoxLayout;
    rxStatusRow->setSpacing(12);
    rxStatusRow->addWidget(p_->statusState, 1);
    rxStatusRow->addWidget(p_->association, 1);
    rl->addLayout(rxStatusRow);
    scroll->setWidget(receivePage);
#ifdef SIM_MODEL_PREVIEW
    scroll->retainTrackingWorkspace(tracking);
#endif
    receivePage->setAutoFillBackground(false);
    scroll->viewport()->setAutoFillBackground(false);
    return scroll;
}

QWidget *V2Window::createReportPage() {
    auto *reportPage = new QWidget;
    auto *reportLayout = new QVBoxLayout(reportPage);
    reportLayout->setContentsMargins(0, 8, 0, 0);
    reportLayout->setSpacing(8);
    auto *reportActions = new QHBoxLayout;
    reportActions->setSpacing(8);
    auto *exp = new QPushButton(QStringLiteral("导出当前收发报告"));
    exp->setObjectName("primary");
    auto *archives = new QPushButton(QStringLiteral("打开每轮运行档案"));
    reportActions->addWidget(exp);
    reportActions->addWidget(archives);
    reportActions->addStretch();
    reportLayout->addLayout(reportActions);
    p_->acceptance =
        table({QStringLiteral("要求"), QStringLiteral("测量口径"), QStringLiteral("阈值"),
               QStringLiteral("实测值"), QStringLiteral("结果"), QStringLiteral("原因")},
              "v2Acceptance");
    reportLayout->addWidget(p_->acceptance, 1);
    connect(archives, &QPushButton::clicked, this, [] {
        const auto directory =
            QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/v2-runs";
        QDir().mkpath(directory);
        QDesktopServices::openUrl(QUrl::fromLocalFile(directory));
    });
    connect(exp, &QPushButton::clicked, this, &V2Window::exportReport);
    return reportPage;
}

QWidget *V2Window::createLogCard() {
    auto *logCard = new QFrame;
    logCard->setObjectName("card");
    auto *logLayout = new QVBoxLayout(logCard);
    logLayout->setContentsMargins(12, 8, 12, 10);
    logLayout->setSpacing(4);
    auto *logHead = new QHBoxLayout;
    auto *logTitle = new QLabel(QStringLiteral("运行日志"));
    logTitle->setObjectName("sectionTitle");
    logHead->addWidget(logTitle);
    logHead->addStretch();
    auto *clearLog = new QPushButton(QStringLiteral("清空"));
    clearLog->setObjectName("ghost");
    clearLog->setCursor(Qt::PointingHandCursor);
    logHead->addWidget(clearLog);
    logLayout->addLayout(logHead);
    p_->log = new QPlainTextEdit;
    p_->log->setReadOnly(true);
    p_->log->setMaximumBlockCount(300);
    p_->log->setFixedHeight(72);
    logLayout->addWidget(p_->log);
    connect(clearLog, &QPushButton::clicked, p_->log, &QPlainTextEdit::clear);
    return logCard;
}

void V2Window::initializeControls() {
    QSettings settings;
    int index = p_->profile->findData(settings.value("v2/networkMbps", 1000).toUInt());
    if (index < 0) {
        index = 1;
        p_->log->appendPlainText(QStringLiteral("保存的网络档位无效，已恢复为 1GbE。"));
    }
    p_->profile->setCurrentIndex(index);
    connect(p_->ndiOn, &QCheckBox::toggled, p_->ndiStatusPanel,
            &ui::NdiStatusPanel::setSourceEnabled);
    connect(p_->tools, &QSpinBox::valueChanged, this, [this] {
        if (p_->ndiFile->text().trimmed().isEmpty())
            updateNdiHandles(false);
    });
    connect(p_->ndiFile, &QLineEdit::textChanged, this, [this] { updateNdiHandles(true); });
    updateNdiHandles(true);
    connect(p_->ndiStatusPanel, &ui::NdiStatusPanel::modeChanged, this, &V2Window::updateBudget);
    connect(p_->ndiStatusPanel, &ui::NdiStatusPanel::statusEdited, this, [this] {
        p_->session.setNdiStatus(p_->ndiStatusPanel->status());
        updateBudget();
    });
    connect(p_->profile, &QComboBox::currentIndexChanged, this, [this] {
        QSettings().setValue("v2/networkMbps", p_->profile->currentData());
        updateBudget();
    });
    for (auto *s : {p_->epSourceRate, p_->tools, p_->pathLimit})
        connect(s, &QSpinBox::valueChanged, this, [this] {
            updateBudget();
        });
    for (auto *s : {p_->ndiOn, p_->epOn})
        connect(s, &QCheckBox::toggled, this, [this] {
            updateBudget();
        });
    connect(p_->ndiFile, &QLineEdit::textChanged, this, &V2Window::updateBudget);
    connect(p_->epFile, &QLineEdit::textChanged, this, [this](const QString &path) {
        const bool replay = !path.trimmed().isEmpty();
        const QSignalBlocker block(p_->epSourceRate);
        if (!replay && p_->epSourceRate->value() == 0)
            p_->epSourceRate->setValue(v2::Config{}.epSimulationSampleRateHz);
        p_->epSourceRate->setMinimum(replay ? 0 : 1);
        p_->epSourceRate->setSpecialValueText(replay ? QStringLiteral("整帧字节回放") : QString{});
        updateBudget();
    });
    connect(p_->start, &QPushButton::clicked, this, &V2Window::startSending);
    connect(p_->stop, &QPushButton::clicked, this, &V2Window::stopSending);
    connect(p_->receive, &QPushButton::clicked, this, &V2Window::toggleReceiver);
    connect(p_->post, &QPushButton::clicked, this, [this] {
        const auto b = p_->statusBody->text().toUtf8();
        if (b.size() > 1444 || !p_->session.postStatus(Bytes(b.begin(), b.end())))
            p_->log->appendPlainText(
                QStringLiteral("状态未入队：超过 1444 字节、队列已满或运行已停止。"));
    });
    p_->timer.setTimerType(Qt::PreciseTimer);
    p_->timer.setInterval(5);
    connect(&p_->timer, &QTimer::timeout, this, &V2Window::refresh);
    p_->timer.start();
    updateBudget();
}

V2Window::~V2Window() {
    p_->receiverStop = true;
#ifdef SIM_MODEL_PREVIEW
    {
        std::lock_guard<std::mutex> lock(p_->receiverMutex);
        p_->previewQueue.close();
    }
#endif
    p_->session.stop();
    if (p_->receiverWorker.joinable())
        p_->receiverWorker.join();
    refreshReceiver();
    const auto result = p_->session.wait();
    if (p_->sending && !result.reportJson.empty()) {
        p_->senderReport =
            QJsonDocument::fromJson(QByteArray::fromStdString(result.reportJson)).object();
        p_->sending = false;
        p_->archivePending = true;
    }
    if (p_->archivePending)
        archiveRun();
}

v2::Config V2Window::selectedConfig() const {
    v2::Config c;
    c.scheduling = p_->scheduling;
    c.fragmentTrace = p_->options.fragmentTrace;
    c.asioPooledHandler = p_->options.asioPooledHandler;
    c.linkMbps = p_->profile->currentData().toUInt();
    c.targetIp = p_->target->text().trimmed().toStdString();
    c.bindIp = p_->bind->text().trimmed().toStdString();
    c.allowedNackIp = c.targetIp;
    c.targetPort = static_cast<std::uint16_t>(p_->port->value());
    c.commandPort = static_cast<std::uint16_t>(p_->commandPort->value());
    c.ndiTools = static_cast<std::uint32_t>(p_->tools->value());
    c.initialNdiStatus = p_->ndiStatusPanel->status();
    c.ndiStatusEnabled = p_->ndiStatusPanel->sendsStatus();
    c.ndiHandoffGuardUs = static_cast<unsigned>(p_->ndiHandoffGuard->value());
    c.ndiEnabled = p_->ndiOn->isChecked();
    c.epEnabled = p_->epOn->isChecked();
    c.pathLimitMbps = static_cast<unsigned>(p_->pathLimit->value());
    c.durationUs = static_cast<std::uint64_t>(p_->duration->value()) * 1000000;
    c.allowOversubscribed = p_->overload->isChecked();
    c.ndiReplayFile = p_->ndiFile->text().trimmed().toStdString();
    c.epReplayFile = p_->epFile->text().trimmed().toStdString();
    if (c.epReplayFile.empty())
        c.epSimulationSampleRateHz = static_cast<unsigned>(p_->epSourceRate->value());
    else
        c.epReplaySampleRateHz = static_cast<unsigned>(p_->epSourceRate->value());
    c.initialNdiId = p_->nextNdi;
    c.initialEpId = p_->nextEp;
    c.initialStatusSequence = p_->nextStatus;
    return c;
}

void V2Window::updateNdiHandles(bool sourceChanged) {
    const auto path = p_->ndiFile->text().trimmed();
    std::vector<std::uint8_t> handles;
    if (path.isEmpty()) {
        for (int h = 1; h <= p_->tools->value(); ++h)
            handles.push_back(static_cast<std::uint8_t>(h));
    } else {
        // 发送端一次回放一条完整 BX 回复，只读取受协议长度限制的本条回复。
        QFile file(path);
        if (QFileInfo(path).isFile() && file.open(QIODevice::ReadOnly) &&
            file.size() <= qint64(aurora::MaxBxReplyBytes)) {
            const auto bytes = file.read(aurora::MaxBxReplyBytes + 1);
            try {
                const auto reply = aurora::decodeBx(
                    reinterpret_cast<const std::uint8_t *>(bytes.constData()), std::size_t(bytes.size()));
                for (const auto &tool : reply.tools)
                    handles.push_back(tool.handle);
                std::sort(handles.begin(), handles.end());
            } catch (const ProtocolError &) {
                // 用户正在输入路径或文件无效时清空候选，启动回放时由采集器报告具体错误。
            }
        }
    }
    p_->ndiStatusPanel->setAvailableHandles(handles, sourceChanged);
}

void V2Window::setSenderControlsLocked(bool locked) {
    p_->configBox->setEnabled(!locked);
    p_->schedulingButton->setEnabled(!locked);
    p_->ndiStatusPanel->setModeLocked(locked);
    p_->start->setEnabled(!locked);
    p_->stop->setEnabled(locked);
    p_->post->setEnabled(locked);
}

// 界面使用与运行器相同的容量预检。如果选择了回放文件，先取文件实长估算两路同相发送时的最低占线时间。
void V2Window::updateBudget() {
    try {
        const auto c = selectedConfig();
        const auto ndiSize = c.ndiEnabled && !c.ndiReplayFile.empty()
                                 ? QFileInfo(p_->ndiFile->text()).size() : 0;
        const auto epSize = c.epEnabled && !c.epReplayFile.empty()
                                ? QFileInfo(p_->epFile->text()).size() : 0;
        const auto epPayload = v2::epPayloadBytes(c, epSize);
        const auto ndiPayload =
            ndiSize > 0 && c.ndiStatusEnabled
                ? v2::ndiPayloadBytes(static_cast<std::size_t>(ndiSize), c.initialNdiStatus)
                : static_cast<std::size_t>(ndiSize);
        const auto b = v2::preflight(c, ndiPayload, epPayload);
        const auto verdict =
            b.feasible ? QStringLiteral(
                             "容量预检通过；主机停顿、状态突发、设备时序和物理出线仍需独立验证。")
                       : QStringLiteral(
                             "容量预检未通过：声明负载超过平均容量或 15/18 ms 最小串行化预算。");
        p_->budget->setText(
            QStringLiteral("所选 %1 Mbps；本机连接速率在启动时检测；有效预算 %2 Mbps。理论线路占用 "
                           "%3%。NDI %4 字节，电生理每帧最多 %5 字节（%6 个 UDP 分片）。同相出线下限 %7 ms。\n%8 NDI "
                           "≤15ms、电生理 ≤18ms，附加抖动目标 <1ms 保持不变。")
                .arg(c.linkMbps)
                .arg(b.effectiveMbps)
                .arg(b.utilization * 100, 0, 'f', 3)
                .arg(b.ndiBytes)
                .arg(b.epBytes)
                .arg(b.epBytes ? fragmentCount(b.epBytes) : 0)
                .arg(b.synchronousWireUs / 1000, 0, 'f', 3)
                .arg(verdict));
    } catch (const std::exception &e) {
        p_->budget->setText(QString::fromUtf8(e.what()));
    }
}

void V2Window::startSending() {
    if (p_->archivePending) {
        archiveRun();
        if (p_->archivePending)
            return;
    }
    try {
        if (!p_->ndiFile->text().trimmed().isEmpty())
            updateNdiHandles(false);
        auto c = selectedConfig();
        c.runId = QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss-zzz").toStdString();
        v2::validateConfig(c);
        QSettings s;
        s.setValue("v2/target", p_->target->text());
        s.setValue("v2/bind", p_->bind->text());
        s.setValue("v2/port", p_->port->value());
        s.setValue("v2/commandPort", p_->commandPort->value());
        s.setValue("v2/networkMbps", c.linkMbps);
        refreshReceiver();
        p_->receiverBaseline = receiverReportForExport();
        p_->baselineRun = QString::fromStdString(c.runId);
        p_->baselineConfig = c;
        p_->baselineGeneration = p_->receiverGeneration;
        // 接收端在运行中锁定对端。连续发送会话应尽量复用系统上次分配的源端口，以便被同一接收端识别。
        if (c.commandPort)
            p_->autoPortKey.clear();
        p_->reusingAutoPort = !c.commandPort && p_->autoPortKey == routeKey(c);
        if (p_->reusingAutoPort)
            c.commandPort = p_->previousSourcePort;
        // 新一轮的显示、接收和消费统计使用同一起点。保留上次显示的帧号，
        // 避免把界面上残留的旧帧再算一次。
        p_->displayedFrames = {};
        p_->displayMaxDelayUs = {};
        p_->displayPeak = {};
        p_->displayMaxWaitUs = {};
        p_->displayMaxApplyUs = {};
        p_->displayLate = {};
        p_->worstWidgetFrame = {};
        p_->senderRefresh = {};
        p_->receiverRefresh = {};
        p_->receiverSnapshot = {};
        p_->receiverPresentation = {};
        p_->previewLog = {};
        p_->previewRequest = {};
        {
            std::lock_guard<std::mutex> lock(p_->receiverMutex);
            p_->widgetQueueDrops = {};
        }
        const auto modules = p_->receiverBaseline["modules"].toObject();
        const auto observed = p_->receiverBaseline["observed_host_us"].toString().toULongLong();
        const auto now = monotonicUs();
        p_->baselineReady = p_->receiverRunning &&
                            p_->receiverBaseline["receiver_generation"].toInteger(-1) ==
                                static_cast<qint64>(p_->receiverGeneration) &&
                            p_->receiverBaseline["receiver_port"].toInt() == c.targetPort &&
                            observed && now >= observed && now - observed < 100000 &&
                            modules.contains("1") && modules.contains("2") &&
                            modules["1"].toObject()["activeFrames"].toInteger() == 0 &&
                            modules["2"].toObject()["activeFrames"].toInteger() == 0 &&
                            p_->receiverBaseline["source_rejected"].toInteger() == 0;
        p_->session.start(c);
        p_->sending = true;
        p_->finishing = false;
        p_->stop->setText(QStringLiteral("停止发送"));
        setSenderControlsLocked(true);
        p_->runState->setText(QStringLiteral("准备 / 发送中"));
        p_->log->appendPlainText(QStringLiteral("开始 V2 运行 %1（传输后端：Boost.Asio "
                                                "异步）。所有模块序号续用；采样来源：模拟或回放。")
                                     .arg(QString::fromStdString(c.runId)));
    } catch (const std::exception &e) {
        p_->log->appendPlainText(QString::fromUtf8(e.what()));
        p_->runState->setText(QStringLiteral("启动失败"));
    }
}

void V2Window::stopSending() {
    p_->post->setEnabled(false);
    if (p_->finishing) {
        p_->session.stop();
        p_->stop->setEnabled(false);
        p_->runState->setText(QStringLiteral("正在取消剩余发送"));
        return;
    }
    p_->finishing = true;
    p_->session.finish();
    p_->stop->setText(QStringLiteral("立即停止"));
    p_->runState->setText(QStringLiteral("正在完成已构建帧并处理补发"));
}

void V2Window::presentSenderReport(const QJsonObject &report) {
    if (p_->sending && !p_->baselineConfig.commandPort &&
        p_->baselineGeneration == p_->receiverGeneration &&
        report["run_id"].toString() == p_->baselineRun) {
        const auto port = report["local_port"].toInt();
        if (port > 0) {
            p_->previousSourcePort = static_cast<quint16>(port);
            p_->autoPortKey = routeKey(p_->baselineConfig);
        } else if (p_->reusingAutoPort && report["finished"].toBool() &&
                   !report["error"].toString().isEmpty()) {
            p_->reusingAutoPort = false;
            const auto feasible = report["preflight"].toObject().value("feasible");
            const bool rejectedBeforeOpen =
                !p_->baselineConfig.allowOversubscribed && feasible.isBool() && !feasible.toBool();
            if (!rejectedBeforeOpen) {
                try {
                    GuiReceiverSocket probe(
                        parseIpv4(QString::fromStdString(p_->baselineConfig.bindIp)),
                        p_->previousSourcePort);
                } catch (const std::exception &) {
                    p_->autoPortKey.clear();
                    p_->log->appendPlainText(
                        QStringLiteral("复查时无法绑定上轮自动端口。下次启动将重新分配；请重新启动"
                                       "锁定旧端口的接收端。"));
                }
            }
        }
    }
    p_->senderReport = report;
    const auto modules = report["modules"].toObject();
    const auto placement = report["worker_placement"].toObject();
    if (!placement.isEmpty()) {
        const auto why = placement["reason"].toString();
        const auto mode = placement["mode"].toString();
        QString state = QStringLiteral("系统调度");
        const bool rollback = placement["rollback"].toBool() || placement["invalid_request"].toBool();
        bool failed = false, active = false, external = false;
        for (const auto *worker : {"sender", "ndi", "ep"}) {
            const auto status = placement[worker].toObject()["status"].toString();
            failed |= status == "restore_failed";
            active |= status == "soft_applied" || status == "applied";
            external |= status == "externally_changed";
        }
        if (failed)
            state = QStringLiteral("调度恢复失败");
        else if (external)
            state = QStringLiteral("外部调度");
        else if (why == "timing_regression_at_end")
            state = placement["profile"] == "reset" || placement["profile"] == "saved"
                        ? QStringLiteral("下次恢复系统调度")
                        : QStringLiteral("选核记录更新失败");
        else if (why == "cooldown")
            state = QStringLiteral("系统调度 · 冷却中");
        else if (rollback)
            state = active && !report["finished"].toBool() ? QStringLiteral("恢复系统调度中")
                                                           : QStringLiteral("已恢复系统调度");
        else if (mode == "manual")
            state = QStringLiteral("手动选核");
        else if (why == "switch_pending")
            state = QStringLiteral("等待切换");
        else if (why == "validating")
            state = QStringLiteral("验证中 %1/2").arg(placement["validation_windows"].toInt());
        else if (why == "verified")
            state = QStringLiteral("选核已验证");
        else if (why == "incomplete_trial")
            state = QStringLiteral("选核未完成验证");
        else if (why == "candidate_ready")
            state = QStringLiteral("下次继续学习");
        else if (why == "soft_selection" && placement["reused"].toBool())
            state = QStringLiteral("已复用选核");
        else if (!placement["excluded"].toString().isEmpty())
            state = QStringLiteral("已自动选核");
        else if (why == "learning" && !report["finished"].toBool())
            state = QStringLiteral("自动学习 %1 s").arg(placement["observed_seconds"].toInt());
        QStringList parts{state};
        for (int i = 1; i <= 2; ++i) {
            const auto wait = modules[QString::number(i)].toObject()["producer_wait"].toObject();
            if (wait["lead_initial_us"].toInt())
                parts << QStringLiteral("%1 %2 µs").arg(i == 1 ? "NDI" : "EP").arg(wait["lead_us"].toInt());
        }
        p_->schedulingStatus->setText(parts.join(QStringLiteral(" · ")));
        static const QHash<QString, QString> reasons{
            {"learning", QStringLiteral("仍在收集传输数据")},
            {"candidate_ready", QStringLiteral("已记录观察结果，下次同类传输继续学习")},
            {"switch_pending", QStringLiteral("等待目标线程在采样或发包空隙切换")},
            {"validating", QStringLiteral("已切换，正在对比采样和发包间隔的超限率")},
            {"verified", QStringLiteral("本次选核已通过两轮验证")},
            {"incomplete_trial", QStringLiteral("本次传输结束前未完成两轮验证")},
            {"switch_timeout", QStringLiteral("未能及时完成切换，已请求恢复系统调度")},
            {"placement_failed", QStringLiteral("无法使用候选范围，已请求恢复系统调度")},
            {"workload_changed", QStringLiteral("链路速率或传输条件已改变，原对照不再适用")},
            {"topology_changed", QStringLiteral("可用处理器范围发生变化")},
            {"counters_unavailable", QStringLiteral("无法持续获取处理器统计")},
            {"monitor_unavailable", QStringLiteral("处理器监测不可用")},
            {"cooldown", QStringLiteral("暂由系统调度，避免频繁切换")},
            {"no_benefit", QStringLiteral("本轮选核未能降低超限次数，恢复系统调度")},
            {"manual_mask", QStringLiteral("按指定的逻辑处理器范围运行")},
            {"soft_selection", QStringLiteral("自动选核已生效")},
            {"timing_regression", QStringLiteral("采样或发包间隔超限率增加")},
            {"timing_regression_at_end", QStringLiteral("本轮结束复核发现间隔超限率明显上升")},
            {"delivery_regression", QStringLiteral("发生跳采、首发超期或传输异常")},
            {"no_stable_hotspot", QStringLiteral("暂无需要持续避开的处理器")},
            {"too_few_cores", QStringLiteral("可用物理核心不足")},
            {"hotspots_changed", QStringLiteral("处理器热点发生变化")},
            {"external_cpu_sets", QStringLiteral("系统已有处理器分配")},
            {"outside_allowed", QStringLiteral("指定编号超出可用范围")},
            {"invalid_mask", QStringLiteral("处理器掩码无效")},
            {"incomparable_run", QStringLiteral("本轮未用于学习")},
            {"special_workload", QStringLiteral("当前运行模式不参与学习")},
            {"default", QStringLiteral("由系统调度")}};
        QStringList details{reasons.value(why, state)};
        const auto target = placement["target_worker"].toString();
        if (target == "ndi" || target == "ep")
            details << QStringLiteral("本次调整对象为 %1 采样线程").arg(target.toUpper());
        else if (target == "sender")
            details << QStringLiteral("本次调整对象为 UDP 发送线程");
        if (why == "cooldown")
            details << reasons.value(placement["last_rollback"].toString());
        if (placement["reused"].toBool())
            details << QStringLiteral("启动时复用了上次验证的范围");
        if (const auto count = placement["switches"].toInt(); count > 0)
            details << QStringLiteral("传输中已切换 %1 次").arg(count);
        if (!rollback && !failed && !external) {
            const auto pending = placement["pending_excluded"].toString();
            const auto excluded = placement["excluded"].toString();
            const auto next = placement["next_excluded"].toString();
            if (!pending.isEmpty())
                details << QStringLiteral("准备避开（组号:编号） %1").arg(pending);
            if (!excluded.isEmpty())
                details << QStringLiteral("本次避开（组号:编号） %1").arg(excluded);
            if (!next.isEmpty() && next != pending && next != excluded)
                details << QStringLiteral("候选范围中避开（组号:编号） %1").arg(next);
        }
        if (placement["profile"] == "write_failed")
            details << QStringLiteral("无法保存本轮学习记录。");
        p_->schedulingStatus->setToolTip(details.join('\n'));
    }
    p_->senderStats->setRowCount(2);
    const auto config = report["config"].toObject();
    const auto link = report["link_observation"].toObject();
    if (!config.isEmpty())
        p_->budget->setText(
            QStringLiteral("所选档位 %1；本机检测速率 %2 Mbps；有效调度预算 %3 Mbps；已知路径上限 "
                           "%4 Mbps（0 为未知）。\n%5\nNDI ≤15ms、电生理 ≤18ms；附加抖动目标 "
                           "<1ms。链路能力与实际出线时序分别验收。")
                .arg(text(config["network_profile"]), text(link["local_link_mbps"]),
                     text(config["effective_link_mbps"]), text(config["path_limit_mbps"]),
                     link["loopback"].toBool()
                         ? QStringLiteral("当前是本机环回，真实网口与物理出线未检测。")
                         : QStringLiteral("已观测到非环回路由；物理出线时刻仍需独立验证。")));
    for (int i = 0; i < 2; ++i) {
        const auto m = modules[QString::number(i + 1)].toObject();
        cell(p_->senderStats, i, 0, i ? QStringLiteral("电生理") : QStringLiteral("NDI"));
        int col = 1;
        for (const auto *key :
             {"built", "initial_complete", "skipped_slots", "deadline_misses", "retransmissions"})
            cell(p_->senderStats, i, col++, text(m[key]));
        cell(p_->senderStats, i, 6, text(m["initial_duration"].toObject()["max_us"]));
        cell(p_->senderStats, i, 7, text(m["ingress_rejected_frames"]));
    }
    const auto rows = report["acceptance"].toArray();
    p_->acceptance->setRowCount(rows.size());
    int row = 0;
    for (const auto &value : rows) {
        const auto r = value.toObject();
        int col = 0;
        for (const auto *key : {"requirement", "measurement", "threshold", "measured"})
            cell(p_->acceptance, row, col++, text(r[key]));
        cell(p_->acceptance, row, 4, verdict(r["status"].toString()));
        cell(p_->acceptance, row, 5, text(r["reason"]));
        ++row;
    }
    if (p_->acceptance->isVisible())
        p_->acceptance->resizeRowsToContents();
}

void V2Window::presentReceiverReport(const QJsonObject &report) {
    p_->presentedUpdate.reset();
    p_->receiverReport = report;
    applyReceiverView(report["display"].toObject());
}

void V2Window::syncWaveControls() {
    const bool timed = p_->wave->isTimedReplay();
    if (timed != p_->timedWaveControls) {
        p_->timedWaveControls = timed;
        p_->epSampleRate->setEnabled(!timed);
        p_->epSampleRate->setToolTip(timed ? QStringLiteral("采样率取自发送端的电生理数据帧。")
                                           : QStringLiteral("无采样率信息的单帧数据使用此设置。"));
        const QSignalBlocker block(p_->epTimeView);
        p_->epTimeView->setItemText(0, timed ? QStringLiteral("跟随最新") : QStringLiteral("整帧展开"));
        p_->epTimeView->setItemText(1, timed ? QStringLiteral("全程概览") : QStringLiteral("等比方格"));
        p_->epTimeView->setCurrentIndex(0);
        if (timed)
            p_->wave->setStreamOverview(false);
        else {
            p_->wave->setFitFrame(true);
            p_->wave->setSampleRateHz(p_->rawSampleRate);
        }
    }
    const QSignalBlocker block(p_->epSampleRate);
    p_->epSampleRate->setValue(timed ? p_->wave->sampleRateHz() : p_->rawSampleRate);
}

std::uint64_t V2Window::applyReceiverView(const QJsonObject &view, unsigned observedModule) {
    if (view == p_->lastDisplay)
        return 0;
    const bool stopped = view["stopped"].toBool();
    const bool stopChanged = stopped != p_->lastDisplay["stopped"].toBool();
    if (stopChanged || view["ndi"] != p_->lastDisplay["ndi"]) {
        const auto ndi = view["ndi"].toObject();
        const auto tools = ndi["tools"].toArray();
        const auto legacyValues = ndi["status_values"].toArray();
        const bool hasLegacyStatus = legacyValues.size() == qsizetype(v2::NdiStatusFields.size());
        const bool perTool = ndi["status_scope"] == QStringLiteral("per_tool");
        const bool hasNdi =
            ndi.contains("frame_id") || hasLegacyStatus || perTool || !tools.isEmpty();
        const auto previous = p_->lastDisplay["ndi"].toObject();
        const auto previousTools = previous["tools"].toArray();
        const bool statusScopeChanged = previous["status_scope"] != ndi["status_scope"] ||
                                        previous.contains("status_values") != hasLegacyStatus;
        if (stopChanged || previous.isEmpty() || statusScopeChanged ||
            previous["status_values"] != ndi["status_values"] ||
            previous["stale"] != ndi["stale"] ||
            previous.contains("frame_id") != ndi.contains("frame_id") ||
            previousTools.isEmpty() != tools.isEmpty()) {
            QString summary = QStringLiteral("等待 NDI 帧");
            if (hasNdi) {
                summary = stopped                 ? QStringLiteral("接收已停止 · ")
                          : ndi["stale"].toBool() ? QStringLiteral("已过期 · ")
                                                  : QString{};
                if (hasLegacyStatus) {
                    QStringList parts;
                    for (std::size_t i = 0; i < v2::NdiStatusFields.size(); ++i)
                        parts << QStringLiteral("%1 %2").arg(
                            QString::fromUtf8(v2::NdiStatusFields[i].name),
                            statusValue(i, legacyValues.at(i)));
                    summary += QStringLiteral("旧版整帧状态 · ") + parts.join(QStringLiteral(" / "));
                } else if (perTool)
                    summary += QStringLiteral("逐工具状态 · NaN 表示该工具无此项状态值");
                else
                    summary += QStringLiteral("无附加状态（原始 BX）");
            }
            p_->ndiStatusSummary->setText(summary);
        }
        const int oldRows = p_->toolsTable->rowCount();
        if (oldRows != tools.size())
            p_->toolsTable->setRowCount(tools.size());
        for (int row = 0; row < tools.size(); ++row) {
            const auto t = tools.at(row).toObject();
            const auto state = t["state"].toString();
            const bool valid = state == "valid" && !ndi["stale"].toBool() && !stopped;
            const auto tracking = state == "valid"            ? QStringLiteral("有效")
                                  : state == "missing"        ? QStringLiteral("未跟踪")
                                  : state == "disabled"       ? QStringLiteral("已禁用")
                                  : state == "invalid status" ? QStringLiteral("端口异常")
                                                              : state;
            cell(p_->toolsTable, row, 0, text(t["handle"]));
            cell(p_->toolsTable, row, 1,
                 stopped                 ? QStringLiteral("接收已停止")
                 : ndi["stale"].toBool() ? QStringLiteral("已过期")
                                         : tracking);
            cell(p_->toolsTable, row, 2,
                 valid ? bxComponents(t["position"]) : QStringLiteral("无有效位置"));
            cell(p_->toolsTable, row, 3,
                 valid ? bxComponents(t["quaternion"]) : QStringLiteral("无有效姿态"));
            cell(p_->toolsTable, row, 4, valid && t["quality"].isDouble()
                                                 ? QString::number(t["quality"].toDouble(), 'g', 7)
                                                 : QStringLiteral("不适用"));
            cell(p_->toolsTable, row, 5,
                 state == "disabled" ? QStringLiteral("不适用") : text(t["port_status"]));
            cell(p_->toolsTable, row, 6,
                 state == "disabled" ? QStringLiteral("不适用") : text(t["source_frame"]));
            if (row < oldRows && row < previousTools.size() && !statusScopeChanged) {
                const auto previousTool = previousTools.at(row).toObject();
                if (previousTool["role"] == t["role"] &&
                    previousTool["status_values"] == t["status_values"])
                    continue;
            }
            const auto role = t["role"].toInt();
            const bool pfa = role == int(v2::NdiToolRole::Pfa);
            const bool cs = role == int(v2::NdiToolRole::Cs);
            cell(p_->toolsTable, row, 7,
                 pfa                        ? QStringLiteral("PFA 导管")
                 : cs                       ? QStringLiteral("CS 导管")
                 : perTool || hasLegacyStatus ? QStringLiteral("未关联")
                                              : QStringLiteral("无附加状态"));
            const auto values = t["status_values"].toArray();
            std::array<QString, v2::NdiStatusFields.size()> labels;
            for (std::size_t i = 0; i < labels.size(); ++i) {
                const bool applicable = perTool && role == int(v2::NdiStatusFields[i].role);
                labels[i] = applicable && qsizetype(i) < values.size()
                                ? statusValue(i, values.at(i)) : QStringLiteral("NaN");
                cell(p_->toolsTable, row, 10 + int(i), labels[i]);
            }
            cell(p_->toolsTable, row, 8, pfa ? labels[1] : cs ? labels[2] : QStringLiteral("NaN"));
            cell(p_->toolsTable, row, 9, pfa ? labels[4] : cs ? labels[3] : QStringLiteral("NaN"));
        }
    }
    if (stopChanged || view["ep"] != p_->lastDisplay["ep"]) {
        const auto ep = view["ep"].toObject();
        const auto freshness = stopped                ? QStringLiteral("接收已停止")
                               : ep["stale"].toBool() ? QStringLiteral("已过期")
                                                      : QStringLiteral("最近已消费");
        if (ep["timed_replay"].toBool() && p_->wave->isTimedReplay()) {
            const auto rate = p_->wave->sampleRateHz();
            const auto position = p_->wave->historyFirstSample() + p_->wave->sampleCount();
            const auto state = stopped                   ? QStringLiteral("接收已停止")
                               : p_->wave->replayEndSeen() ? QStringLiteral("已收末块")
                               : ep["stale"].toBool()     ? QStringLiteral("等待后续采样")
                                                         : QStringLiteral("接收中");
            auto progress = QString::number(double(position) / rate, 'f', 2);
            if (!p_->wave->isContinuousSimulation())
                progress += QStringLiteral(" / %1").arg(double(p_->wave->totalSamples()) / rate, 0, 'f', 2);
            p_->epState->setText(QStringLiteral("%1 · %2 s").arg(state, progress));
        } else if (ep.contains("frame_id")) {
            p_->epState->setText(QStringLiteral("帧 %1 · %2 字节 · %3")
                                     .arg(text(ep["frame_id"]), text(ep["bytes"]), freshness));
        }
        if (!p_->wave->isTimedReplay()) {
            if (stopped || ep["stale"].toBool())
                p_->wave->clear(freshness);
            else if (observedModule != v2::EpModule &&
                     ep["frame_id"] != p_->lastDisplay["ep"].toObject()["frame_id"])
                p_->wave->clear();
        }
    }
    if (p_->lastDisplay.isEmpty() || stopChanged || view["status"] != p_->lastDisplay["status"]) {
        const auto status = view["status"].toObject();
        const auto format = stopped ? QStringLiteral("接收已停止，最后状态序号 %1：%2")
                                    : QStringLiteral("状态序号 %1：%2");
        p_->statusState->setText(format.arg(text(status["sequence"]), text(status["text"])));
    }
    if (p_->lastDisplay.isEmpty() || stopChanged ||
        view["association_delta_us"] != p_->lastDisplay["association_delta_us"]) {
        p_->association->setText(stopped ? QStringLiteral("接收已停止，无当前关联")
            : QStringLiteral("跨模块最近邻时间差：%1 μs；共同硬件时间域未验证，真实同步验收未检测。")
                  .arg(text(view["association_delta_us"])));
    }
    p_->lastDisplay = view;
    if (stopped)
        return 0;
    const auto updated = monotonicUs();
    std::uint64_t observedUpdate = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const auto item = view[i == 0 ? "ndi" : "ep"].toObject();
        if (!item.contains("frame_id"))
            continue;
        const auto id = static_cast<std::uint32_t>(item["frame_id"].toInteger());
        if (!p_->haveDisplayed[i] || id != p_->displayedIds[i]) {
            p_->haveDisplayed[i] = true;
            p_->displayedIds[i] = id;
            ++p_->displayedFrames[i];
            const auto completed =
                static_cast<std::uint64_t>(item["host_completed_us"].toInteger());
            if (completed && updated >= completed) {
                const auto delay = updated - completed;
                if (observedModule == i + 1)
                    observedUpdate = updated;
                if (!p_->displayPeak[i].updated || delay > p_->displayMaxDelayUs[i]) {
                    p_->displayMaxDelayUs[i] = delay;
                    p_->displayPeak[i] = {id, completed, updated, p_->tabs->currentIndex(),
                                          isVisible(), isMinimized()};
                }
                if (delay > (i == 0 ? 16667ull : 20000ull))
                    ++p_->displayLate[i];
            }
        }
    }
    return observedUpdate;
}

void V2Window::refreshSender(bool force) {
    if (!p_->sending)
        return;
    const auto now = monotonicUs();
    const bool finished = !p_->session.busy();
    if (!finished && !force &&
        ((!p_->senderStats->isVisible() && !p_->acceptance->isVisible()) ||
         now - p_->lastSenderPollUs < 500000))
        return;
    p_->lastSenderPollUs = now;
    const auto result = finished ? p_->session.wait() : p_->session.snapshot();
    if (!result.reportJson.empty())
        presentSenderReport(
            QJsonDocument::fromJson(QByteArray::fromStdString(result.reportJson)).object());
    if (finished) {
        p_->nextNdi = result.nextNdiId;
        p_->nextEp = result.nextEpId;
        p_->nextStatus = result.nextStatusSequence;
        p_->sending = false;
        p_->stop->setText(QStringLiteral("停止发送"));
        p_->archivePending = true;
        p_->archiveDueUs = now + 200000;
        setSenderControlsLocked(false);
        p_->runState->setText(result.success ? QStringLiteral("已停止，正在整理本轮报告")
                                             : QStringLiteral("已停止，请查看错误及验收"));
        if (!result.error.empty())
            p_->log->appendPlainText(QString::fromStdString(result.error));
    }
    p_->senderRefresh.add(monotonicUs() - now);
}

void V2Window::refresh() {
    refreshSender();
    refreshReceiver(ui::WidgetFrameDrain::Timer);
    if (!p_->receiverRunning && p_->receiverWorker.joinable()) {
        p_->receiverWorker.join();
        refreshReceiver();
        p_->receive->setText(QStringLiteral("启动接收"));
        p_->receive->setEnabled(true);
        p_->receiverBind->setEnabled(true);
        p_->receiverPort->setEnabled(true);
        if (!p_->receiveState->text().startsWith(QStringLiteral("接收停止")))
            p_->receiveState->setText(QStringLiteral(
                "接收已停止。重启会清空本地会话；请与发送端协调并换用新端口隔离旧报文。"));
    }
    if (p_->archivePending && monotonicUs() >= p_->archiveDueUs)
        archiveRun();
}

// 唤醒事件只服务于创建它的接收会话。即使旧事件较晚抵达，也不能把旧数据送进新会话的控件。
bool V2Window::event(QEvent *event) {
    if (event->type() == WidgetFramesReady::eventType()) {
        const auto &ready = *static_cast<const WidgetFramesReady *>(event);
        if (ready.wake)
            ready.wake->eventEntered.store(monotonicUs());
        if (ready.generation == p_->receiverGeneration)
            refreshReceiver(ui::WidgetFrameDrain::FrameEvent, ready.wake ? ready.wake->sequence : 0);
        return true;
    }
    return QMainWindow::event(event);
}

// 在锁内交换待显示帧和快照，解锁后才更新控件、统计展示延迟。逐帧通知和定时刷新从同一批缓冲取数据。
void V2Window::refreshReceiver(ui::WidgetFrameDrain drain, std::uint64_t drainWakeSequence) {
    const bool framesOnly = drain == ui::WidgetFrameDrain::FrameEvent;
    const auto refreshStarted = monotonicUs();
    std::optional<ReceiverUpdate> latest;
    std::deque<Impl::WidgetFrame> frames;
    std::uint64_t batchTaken = 0;
    std::shared_ptr<const ui::WidgetWakeTiming> batchWake;
    QString message;
#ifdef SIM_MODEL_PREVIEW
    std::optional<BxPreview> preview;
    const bool previewVisible =
        !framesOnly && p_->preview &&
        (!p_->receiverRunning || (p_->preview->isVisible() && !isMinimized()));
#endif
    {
        std::lock_guard<std::mutex> lock(p_->receiverMutex);
        if (p_->options.fragmentTrace && !p_->widgetFrames.empty())
            batchWake = p_->pendingWidgetWake;
        if (framesOnly) {
            p_->widgetWakePosted = false;
            p_->pendingWidgetWake.reset();
        } else {
            latest.swap(p_->receiverLatest);
            message.swap(p_->receiverError);
#ifdef SIM_MODEL_PREVIEW
            if (previewVisible)
                preview = p_->previewQueue.take(refreshStarted, p_->preview->busy(),
                                                p_->receiverRunning);
#endif
        }
        frames.swap(p_->widgetFrames);
        if (p_->options.fragmentTrace && !frames.empty())
            batchTaken = monotonicUs();
    }
    p_->receiverSnapshot.add(monotonicUs() - refreshStarted);
    for (const auto &frame : frames) {
        const auto index = frame.module - 1;
        const auto started = monotonicUs();
        const auto completed =
            static_cast<std::uint64_t>(frame.view["host_completed_us"].toInteger());
        auto view = p_->lastDisplay;
        view["stopped"] = false;
        if (frame.module == v2::EpModule) {
            p_->wave->showPayload(frame.epPayload);
            syncWaveControls();
            auto ep = frame.historical ? view["ep"].toObject() : frame.view;
            ep["sample_count"] = static_cast<qint64>(p_->wave->sampleCount());
            if (p_->wave->isTimedReplay()) {
                ep["timed_replay"] = true;
                ep["total_samples"] = p_->wave->isContinuousSimulation()
                                          ? QJsonValue(QJsonValue::Null)
                                          : QJsonValue(static_cast<qint64>(p_->wave->totalSamples()));
                ep["history_start"] = static_cast<qint64>(p_->wave->historyFirstSample());
                ep["received_in_history"] = static_cast<qint64>(p_->wave->receivedSampleCount());
                ep["end_seen"] = p_->wave->replayEndSeen();
            }
            if (p_->wave->sampleCount())
                ep["format"] = QStringLiteral("float32le");
            if (!p_->wave->payloadStatus().isEmpty())
                ep["preview_status"] = p_->wave->payloadStatus();
            else
                ep.remove("preview_status");
            view["ep"] = ep;
        } else {
            view["ndi"] = frame.view;
        }
        const auto updated = applyReceiverView(view, frame.module);
        if (frame.historical)
            continue;
        if (frame.enqueuedUs && updated)
            p_->worstWidgetFrame[index].retainWorst({
                p_->displayedIds[index], frame.queueDepth, drain, completed, frame.enqueuedUs,
                batchTaken, started, updated, batchWake, drainWakeSequence, frame.inheritedWake});
        p_->displayMaxWaitUs[index] = std::max(p_->displayMaxWaitUs[index], started - completed);
        p_->displayMaxApplyUs[index] =
            std::max(p_->displayMaxApplyUs[index], monotonicUs() - started);
    }
    if (latest && latest->generation == p_->receiverGeneration) {
        const auto presentationStarted = monotonicUs();
        presentReceiverReport(displayReport(*latest, p_->lastDisplay));
        p_->presentedUpdate = std::move(latest);
        p_->receiverPresentation.add(monotonicUs() - presentationStarted);
    }
    if (!message.isEmpty())
        p_->receiveState->setText(message);
#ifdef SIM_MODEL_PREVIEW
    if (preview) {
        const auto logStarted = monotonicUs();
        p_->log->appendPlainText(
            QStringLiteral("NDI 对象 #%1 传输完成（BX %2 字节，主机完成 %3 μs），提交 BX 解码。")
                .arg(preview->frameId)
                .arg(preview->bytes.size())
                .arg(preview->completedUs));
        p_->previewLog.add(monotonicUs() - logStarted);
        const auto requestStarted = monotonicUs();
        p_->preview->showBxObject(preview->bytes,
                                  QStringLiteral("网络接收 · NDI 帧 #%1").arg(preview->frameId));
        p_->previewRequest.add(monotonicUs() - requestStarted);
    }
#endif
    p_->receiverRefresh.add(monotonicUs() - refreshStarted);
}

QJsonObject V2Window::receiverReportForExport() const {
    QJsonObject report;
    if (p_->presentedUpdate) {
        const auto bytes =
            QByteArray::fromStdString(v2::receiverJson(p_->presentedUpdate->snapshot));
        report = QJsonDocument::fromJson(bytes).object();
    }
    for (auto it = p_->receiverReport.constBegin(); it != p_->receiverReport.constEnd(); ++it)
        report.insert(it.key(), it.value());
    if (report.isEmpty())
        return report;
    auto display = p_->lastDisplay;
    auto ep = display["ep"].toObject();
    if (ep["format"] == QStringLiteral("float32le")) {
        ep["unit"] = QStringLiteral("mV");
        ep["sample_rate_hz"] = p_->wave->sampleRateHz();
        ep["mv_per_division"] = p_->wave->voltagePerDivision();
        ep["ms_per_division"] = p_->wave->millisecondsPerDivision();
        ep["zoom_factor"] = p_->wave->zoomFactor();
        if (p_->wave->isManualView())
            ep["time_view"] = "manual";
        else if (p_->wave->isTimedReplay())
            ep["time_view"] = p_->epTimeView->currentIndex() || p_->wave->replayEndSeen()
                                  ? "overview" : "follow";
        else
            ep["time_view"] = p_->epTimeView->currentIndex() == 0 ? "fit_frame" : "square_grid";
        display["ep"] = ep;
    }
    report["display"] = display;
    std::array<std::uint64_t, 2> drops;
    {
        std::lock_guard<std::mutex> lock(p_->receiverMutex);
        drops = p_->widgetQueueDrops;
    }
    QJsonArray rows;
    for (unsigned i = 0; i < 2; ++i) {
        QJsonObject row{
            {"module_id", int(i + 1)},
            {"widget_updated_frames", static_cast<qint64>(p_->displayedFrames[i])},
            {"widget_queue_drops", static_cast<qint64>(drops[i])},
            {"max_complete_to_gui_start_us", static_cast<qint64>(p_->displayMaxWaitUs[i])},
            {"max_gui_apply_us", static_cast<qint64>(p_->displayMaxApplyUs[i])},
            {"max_complete_to_widget_update_us", static_cast<qint64>(p_->displayMaxDelayUs[i])},
            {"updates_after_one_module_period", static_cast<qint64>(p_->displayLate[i])}};
        if (p_->options.fragmentTrace)
            row["worst_frame"] = p_->worstWidgetFrame[i].json();
        const auto &peak = p_->displayPeak[i];
        if (peak.updated)
            row["max_update_endpoint"] = QJsonObject{
                {"frame_id", qint64(peak.frameId)}, {"completed_us", qint64(peak.completed)},
                {"widget_updated_us", qint64(peak.updated)}, {"tab_index", peak.tab},
                {"visible", peak.visible}, {"minimized", peak.minimized}};
        else
            row["max_update_endpoint"] = QJsonValue::Null;
        rows.append(row);
    }
    report["ui_observations"] = QJsonObject{
        {"modules", rows},
        {"measurement",
         "Host receive-complete to Qt widget data update; not physical screen presentation"},
        {"max_update_endpoint_scope", "Window state observed at the update endpoint. "
                                      "Tab 0=sender, 1=receiver, 2=report."},
        {"physical_render_status", "not_tested"}};
    auto profileJson = [](const StageProfile &stage) {
        return QJsonObject{{"calls", static_cast<qint64>(stage.calls)},
                           {"total_us", static_cast<qint64>(stage.totalUs)},
                           {"max_us", static_cast<qint64>(stage.maxUs)}};
    };
    QJsonObject work{{"sender_refresh", profileJson(p_->senderRefresh)},
                     {"receiver_refresh", profileJson(p_->receiverRefresh)},
                     {"receiver_snapshot", profileJson(p_->receiverSnapshot)},
                     {"receiver_presentation", profileJson(p_->receiverPresentation)},
                     {"preview_log", profileJson(p_->previewLog)},
                     {"preview_request", profileJson(p_->previewRequest)}};
#ifdef SIM_MODEL_PREVIEW
    if (p_->preview)
        work["model_preview"] = p_->preview->timingReport();
#endif
    report["ui_work"] = work;
    return report;
}

void V2Window::archiveRun() {
    if (!p_->archivePending)
        return;
    p_->archiveDueUs = monotonicUs() + 30000000;
    const auto directory = p_->options.archiveDirectory.isEmpty()
        ? QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/v2-runs"
        : p_->options.archiveDirectory;
    const auto id = p_->senderReport["run_id"].toString();
    if (id.isEmpty() || !QDir().mkpath(directory)) {
        p_->log->appendPlainText(QStringLiteral("自动归档失败，请手动导出当前报告。"));
        return;
    }
    QString destination = directory + "/" + id + ".json";
    for (unsigned suffix = 1; QFileInfo::exists(destination); ++suffix)
        destination = directory + "/" + id + "-" + QString::number(suffix) + ".json";
    const auto bytes = QJsonDocument(reportForExport()).toJson();
    QSaveFile f(destination);
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit()) {
        p_->log->appendPlainText(QStringLiteral("自动归档失败，请手动导出：") + f.errorString());
        return;
    }
    p_->archivePending = false;
    p_->runState->setText(QStringLiteral("已停止，本轮报告已独立归档"));
    p_->log->appendPlainText(QStringLiteral("本轮档案：") + QDir::toNativeSeparators(destination));
}

void V2Window::exportReport() {
    const auto file = QFileDialog::getSaveFileName(this, QStringLiteral("导出 V2 收发报告"),
                                                   "sim-v2-report.json", "JSON (*.json)");
    if (file.isEmpty())
        return;
    const auto out = reportForExport();
    const auto bytes = QJsonDocument(out).toJson();
    QSaveFile f(file);
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit())
        p_->log->appendPlainText(QStringLiteral("报告保存失败：") + f.errorString());
    else {
        if (!p_->sending)
            p_->archivePending = false;
        p_->log->appendPlainText(QStringLiteral("已导出：") + file);
    }
}

// 把发送、接收和实际显示的观测合并为导出报告，保留各环节的计数，以便区分完整收帧与界面呈现。
QJsonObject V2Window::reportForExport() const {
    const auto sender = p_->sending
                            ? QJsonDocument::fromJson(
                                  QByteArray::fromStdString(p_->session.snapshot().reportJson)).object()
                            : p_->senderReport;
    const auto rx = receiverReportForExport();
    QJsonObject out{
        {"report_schema_version", 1},
        {"product_version", QString::fromLatin1(SIM_PRODUCT_VERSION)},
        {"protocol_version", 2},
        {"sender", sender},
        {"receiver", rx},
        {"exported_utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        {"note", QStringLiteral("本文件保留本地收发证据；累计收包不抵消跳采或首发超期。真实硬件时钟"
                                "、物理出线及真实电生理业务仍需独立验证。")}};
    auto rows = sender["acceptance"].toArray();
    for (const auto &row : rx["acceptance"].toArray())
        rows.append(row);
    const auto &base = p_->receiverBaseline;
    const auto localPort = sender["local_port"].toInt();
    const auto &c = p_->baselineConfig;
    const auto expectedEndpoint =
        QString::fromStdString(c.bindIp) + ":" + QString::number(localPort);
    const auto receiverEnd = rx["observed_host_us"].toString().toULongLong();
    const auto senderEnd = sender["ended_host_us"].toString().toULongLong();
    const bool loopbackTarget = c.targetIp.rfind("127.", 0) == 0 && c.bindIp.rfind("127.", 0) == 0;
    const auto receiverBind = rx["receiver_bind"].toString();
    const bool boundTarget =
        receiverBind == "0.0.0.0" || receiverBind == QString::fromStdString(c.targetIp);
    // 联合报告须核对运行标识、接收会话代号、端点和观测时间，才能从累计计数中提取本轮的交付结果。
    const bool eligible =
        p_->baselineReady && !p_->sending && sender["finished"].toBool() &&
        p_->baselineRun == sender["run_id"].toString() &&
        p_->baselineGeneration == p_->receiverGeneration &&
        rx["receiver_generation"].toInteger(-1) == static_cast<qint64>(p_->baselineGeneration) &&
        loopbackTarget && boundTarget && rx["receiver_port"].toInt() == c.targetPort &&
        localPort > 0 && rx["source_endpoint"].toString() == expectedEndpoint &&
        rx["source_rejected"].toInteger() == 0 && receiverEnd >= senderEnd &&
        receiverEnd - senderEnd >= 100000;
    const auto sm = sender["modules"].toObject();
    const auto rm = rx["modules"].toObject();
    const auto bm = base["modules"].toObject();
    auto count = [](const QJsonValue &v) -> std::optional<std::uint64_t> {
        if (v.isDouble() && v.toInteger(-1) >= 0)
            return static_cast<std::uint64_t>(v.toInteger());
        if (v.isString()) {
            bool valid = false;
            const auto value = v.toString().toULongLong(&valid);
            if (valid)
                return value;
        }
        return std::nullopt;
    };
    for (unsigned i = 0; i < 2; ++i) {
        const auto key = QString::number(i + 1);
        const auto s = sm[key].toObject();
        const auto r = rm[key].toObject();
        const auto b = bm[key].toObject();
        const auto sl = s["ledger"].toObject();
        const auto rl = r["ledger"].toObject();
        const auto bl = b["ledger"].toObject();
        const auto built = count(s["built"]);
        auto delta = [&](const QJsonValue &after,
                         const QJsonValue &before) -> std::optional<std::uint64_t> {
            const auto end = count(after);
            const auto start = count(before);
            if (!eligible || !end || !start || *end < *start)
                return std::nullopt;
            return *end - *start;
        };
        const auto received = delta(rl["count"], bl["count"]);
        const auto consumed = delta(r["consumed"], b["consumed"]);
        bool complete = built && count(sl["count"]) && received && consumed;
        bool agrees = true;
        for (const auto *field : {"id_sum", "crc_sum", "stamp_sum"}) {
            const auto end = count(rl[field]);
            const auto start = count(bl[field]);
            const auto sent = count(sl[field]);
            if (!end || !start || !sent)
                complete = false;
            else if (*end - *start != *sent)
                agrees = false; // 累加校验值按无符号 64 位自然回绕，跨轮差值也按相同模数计算。
        }
        const auto status = !complete || !*built ? QStringLiteral("not_tested")
                                                 : (agrees && count(sl["count"]) == built &&
                                                            received == built && consumed == built
                                                        ? QStringLiteral("pass")
                                                        : QStringLiteral("fail"));
        auto number = [](std::optional<std::uint64_t> v) {
            return v ? QString::number(*v) : QStringLiteral("未检测");
        };
        rows.append(QJsonObject{
            {"id", "gui_local_joint_delivery"},
            {"module_id", int(i + 1)},
            {"requirement", i == 0 ? "NDI local paired receive and consume"
                                   : "EP local paired receive and consume"},
            {"measurement", "Same GUI-run receiver baseline delta; loopback endpoint and receiver "
                            "generation checked; uint64 count/ID/CRC32/timestamp aggregates"},
            {"threshold",
             "Built, completed and consumed counts equal; all bounded ledger aggregates agree"},
            {"measured", QStringLiteral("built=%1; completed_delta=%2; consumed_delta=%3")
                             .arg(number(built))
                             .arg(number(received))
                             .arg(number(consumed))},
            {"status", status},
            {"reason",
             !complete
                 ? QStringLiteral("未建立完整同轮证据：需接收先启动且无在途帧、本机端点匹配、接收未"
                                  "重启、发送结束后至少观察100ms；仅run_id相同不构成线上会话证据。")
                 : QStringLiteral("采用有界汇总对账，不是逐帧字节相同的数学证明；不抵消跳采、首发超"
                                  "期，真实硬件与物理链路另验。")}});
        const auto updates = p_->displayedFrames[i];
        rows.append(QJsonObject{
            {"id", "gui_widget_updates"},
            {"module_id", int(i + 1)},
            {"requirement", i == 0 ? "NDI Qt widget update" : "EP Qt widget update"},
            {"measurement", "Host complete-to-widget-data-update time; distinct observed frames; "
                            "physical presentation not measured"},
            {"threshold", i == 0 ? "<=16667us and consumed frames observed"
                                 : "<=20000us and consumed frames observed"},
            {"measured", QStringLiteral("updates=%1; consumed_delta=%2; max=%3us; late=%4")
                             .arg(updates)
                             .arg(number(consumed))
                             .arg(p_->displayMaxDelayUs[i])
                             .arg(p_->displayLate[i])},
            {"status", !complete || !*consumed
                           ? "not_tested"
                           : (updates == consumed && !p_->displayLate[i] ? "pass" : "fail")},
            {"reason", "Qt data updates are software evidence only; unknown real EP waveform "
                       "layout and hardware screen presentation remain not_tested"}});
    }
    out["acceptance"] = rows;
    out["joint_scope"] =
        QJsonObject{{"eligible", eligible},
                    {"receiver_generation", static_cast<qint64>(p_->receiverGeneration)},
                    {"baseline_generation", static_cast<qint64>(p_->baselineGeneration)},
                    {"baseline_run_id", p_->baselineRun},
                    {"expected_source_endpoint", expectedEndpoint}};
    return out;
}

void V2Window::closeEvent(QCloseEvent *event) {
    p_->session.stop();
    p_->receiverStop = true;
#ifdef SIM_MODEL_PREVIEW
    {
        std::lock_guard<std::mutex> lock(p_->receiverMutex);
        p_->previewQueue.close();
    }
    if (p_->preview)
        p_->preview->stop();
#endif
    event->accept();
}

// 启停接收工作线程。工作线程独占套接字和协议重组器，需显示的数据经队列交给 GUI 线程。
void V2Window::toggleReceiver() {
    if (p_->receiverRunning) {
        p_->receiverStop = true;
#ifdef SIM_MODEL_PREVIEW
        {
            std::lock_guard<std::mutex> lock(p_->receiverMutex);
            p_->previewQueue.finish(p_->preview->fileTaskActive());
        }
#endif
        p_->receive->setEnabled(false);
        p_->receiveState->setText(QStringLiteral("正在停止接收…"));
        return;
    }
    if (p_->receiverWorker.joinable())
        p_->receiverWorker.join();
    std::uint32_t bindAddress = 0;
    try {
        bindAddress = parseIpv4(p_->receiverBind->text().trimmed());
    } catch (const std::exception &) {
        p_->receiveState->setText(QStringLiteral("请输入有效的 IPv4 绑定地址。"));
        return;
    }
    const auto port = static_cast<quint16>(p_->receiverPort->value());
    p_->receiverStop = false;
    p_->receiverRunning = true;
    p_->receiverBind->setEnabled(false);
    p_->receiverPort->setEnabled(false);
    p_->receive->setText(QStringLiteral("停止接收"));
    p_->receiveState->setText(QStringLiteral("接收准备中；只接受本次首个有效数据源的同一端点。"));
    p_->lastDisplay = {};
    p_->displayedFrames = {};
    p_->displayMaxDelayUs = {};
    p_->displayPeak = {};
    p_->displayMaxWaitUs = {};
    p_->displayMaxApplyUs = {};
    p_->displayLate = {};
    p_->worstWidgetFrame = {};
    p_->haveDisplayed = {};
    p_->senderRefresh = {};
    p_->receiverRefresh = {};
    p_->receiverSnapshot = {};
    p_->receiverPresentation = {};
    p_->previewLog = {};
    p_->previewRequest = {};
    p_->toolsTable->setRowCount(0);
    p_->ndiStatusSummary->setText(QStringLiteral("等待 NDI 帧"));
    p_->epState->setText(QStringLiteral("电生理尚未收到"));
    p_->wave->clear();
    syncWaveControls();
    p_->statusState->setText(QStringLiteral("状态尚未收到"));
    p_->association->setText(QStringLiteral("等待两个模块的新数据"));
    const auto generation = ++p_->receiverGeneration;
    p_->autoPortKey.clear();
    p_->receiverReport = {};
    p_->presentedUpdate.reset();
    p_->baselineReady = false;
    {
        std::lock_guard<std::mutex> lock(p_->receiverMutex);
        p_->receiverLatest.reset();
        p_->widgetFrames.clear();
        p_->widgetQueueDrops = {};
        p_->widgetWakePosted = false;
        p_->pendingWidgetWake.reset();
        p_->receiverError.clear();
#ifdef SIM_MODEL_PREVIEW
        p_->previewQueue.begin();
#endif
    }
#ifdef SIM_MODEL_PREVIEW
    p_->preview->beginReceiveSession();
#endif
    p_->receiverWorker = std::thread([this, bindAddress, port, generation] {
        try {
            GuiReceiverSocket socket(bindAddress, port);
            v2::Receiver receiver(true, [] {
                return monotonicUs();
            });
            auto queueFrame =
                [this, generation, &receiver](const v2::Frame &frame, std::uint64_t completed,
                                              const std::shared_ptr<const v2::Frame> &epOwner,
                                              bool historical) {
                    QJsonObject view;
                    std::shared_ptr<const Bytes> epPayload;
                    if (frame.moduleId == v2::EpModule) {
                        epPayload = std::shared_ptr<const Bytes>(epOwner, &epOwner->bytes);
                        view["bytes"] = static_cast<qint64>(epPayload->size());
                    } else {
                        view = ndiDisplay(receiver.latestNdi(), receiver.latestNdiStatus());
                    }
                    view["frame_id"] = static_cast<qint64>(frame.frameId);
                    view["host_completed_us"] = static_cast<qint64>(completed);
                    view["stale"] = false;
#ifdef SIM_MODEL_PREVIEW
                    std::optional<BxPreview> preview;
                    if (p_->preview && frame.moduleId == v2::NdiModule) {
                        const auto offset = receiver.latestNdiBxOffset();
                        preview.emplace(BxPreview{
                            QByteArray(reinterpret_cast<const char *>(frame.bytes.data() + offset),
                                       qsizetype(frame.bytes.size() - offset)),
                            completed, frame.frameId});
                    }
#endif
                    bool notify = false;
                    std::shared_ptr<ui::WidgetWakeTiming> wake;
                    {
                        std::lock_guard<std::mutex> lock(p_->receiverMutex);
#ifdef SIM_MODEL_PREVIEW
                        if (preview)
                            p_->previewQueue.offer(preview);
#endif
                        if (p_->widgetFrames.size() >= 64) {
                            ++p_->widgetQueueDrops[frame.moduleId - 1];
                            return;
                        }
                        p_->widgetFrames.push_back(
                            {frame.moduleId, std::move(view), std::move(epPayload), historical});
                        notify = !p_->widgetWakePosted;
                        if (p_->options.fragmentTrace) {
                            auto &item = p_->widgetFrames.back();
                            item.queueDepth = static_cast<unsigned>(p_->widgetFrames.size());
                            item.enqueuedUs = monotonicUs();
                            item.inheritedWake = !notify;
                            if (notify) {
                                wake = std::make_shared<ui::WidgetWakeTiming>(
                                    ++p_->nextWakeSequence, frame.moduleId, frame.frameId);
                                p_->pendingWidgetWake = wake;
                            }
                        }
                        p_->widgetWakePosted = true;
                    }
                    if (notify) {
                        auto *event = new WidgetFramesReady(generation, wake);
                        if (wake)
                            wake->postStarted.store(monotonicUs());
                        QCoreApplication::postEvent(this, event, Qt::HighEventPriority);
                        if (wake)
                            wake->postReturned.store(monotonicUs());
                    }
                };
            receiver.setFrameConsumer([&](const v2::Frame &frame, std::uint64_t completed) {
                queueFrame(frame, completed,
                           frame.moduleId == v2::EpModule ? receiver.latestEpFrame() : nullptr, false);
            });
            receiver.setLateEpConsumer([&](std::shared_ptr<const v2::Frame> frame, std::uint64_t completed) {
                queueFrame(*frame, completed, frame, true);
            });
            std::uint32_t peer = 0;
            quint16 peerPort = 0;
            bool pinned = false;
            std::uint64_t rejectedSources = 0;
            std::uint64_t feedbackErrors = 0;
            v2::ReceiveLoopStats loop;
            std::uint64_t nextPublish = 0;
            const auto bindAddressText = formatIpv4(bindAddress);
            QString peerAddress;
            auto publish = [&](bool final) {
                const auto now = monotonicUs();
                std::optional<ReceiverUpdate> update{ReceiverUpdate{
                    receiver.snapshot(now), bindAddressText, peerAddress, QStringLiteral("asio"),
                    port, peerPort, generation, now, rejectedSources, feedbackErrors, loop, final}};
                std::lock_guard<std::mutex> lock(p_->receiverMutex);
                // 解锁后再销毁刚被覆盖的帧，以免释放大缓冲区时阻塞接收路径。
                p_->receiverLatest.swap(update);
            };
            auto sendFeedback = [&](const std::vector<Datagram> &packets) {
                if (packets.empty())
                    return;
                // 每组新生成的 NACK 只观察一次套接字可读状态。可读的数据也可能属于另一帧。
                const auto readable = socket.readableNow();
                if (!readable.has_value())
                    ++loop.nackBatchesReadabilityUnknown;
                else if (*readable)
                    ++loop.nackBatchesReadable;
                else
                    ++loop.nackBatchesNotReadable;
                for (const auto &packet : packets) {
                    if (p_->receiverStop)
                        break;
                    if (!socket.sendFeedback(packet, peer, peerPort))
                        ++feedbackErrors;
                }
            };
            {
                std::lock_guard<std::mutex> lock(p_->receiverMutex);
                p_->receiverError =
                    QStringLiteral(
                        "接收已启动（Boost.Asio）：%1:%2；NDI / 电生理独立消费，状态即时应用。")
                        .arg(bindAddressText)
                        .arg(port);
            }
            std::array<std::uint8_t, 1473> buffer;
            auto readOne = [&] {
                std::uint32_t source = 0;
                quint16 sourcePort = 0;
                const auto length = socket.read(buffer.data(), buffer.size(), source, sourcePort);
                if (length < 0)
                    return false;
                if (pinned && (source != peer || sourcePort != peerPort)) {
                    ++rejectedSources;
                    return true;
                }
                const auto *bytes = buffer.data();
                // 首个来源只有在完整通过 DATA 或 STATUS 解码后才可锁定。
                // 本轮 NACK 也会回到这个实际源端点。
                if (!pinned) {
                    try {
                        if (length < 8)
                            throw ProtocolError("short packet");
                        if (bytes[6] == 1)
                            (void)v2::decodeData(bytes, static_cast<std::size_t>(length));
                        else if (bytes[6] == 3)
                            (void)v2::decodeStatus(bytes, static_cast<std::size_t>(length));
                        else
                            throw ProtocolError("not data/status");
                        peer = source;
                        peerAddress = formatIpv4(source);
                        peerPort = sourcePort;
                        pinned = true;
                    } catch (const ProtocolError &) {
                        receiver.receive(bytes, static_cast<std::size_t>(length), monotonicUs());
                        return true;
                    }
                }
                sendFeedback(receiver.receiveAndPollObserved(
                    bytes, static_cast<std::size_t>(length), monotonicUs()));
                return true;
            };
            while (!p_->receiverStop) {
                socket.waitReadable(std::min(receiver.nextDeadlineUs(), nextPublish));
                v2::serviceReceiveBatch(
                    loop, monotonicUs,
                    [&] {
                        return p_->receiverStop.load();
                    },
                    readOne,
                    [&] {
                        sendFeedback(receiver.poll(monotonicUs()));
                    });
                const auto now = monotonicUs();
                if (now >= nextPublish) {
                    publish(false);
                    nextPublish = now + 5000;
                }
            }
            publish(true);
        } catch (const std::exception &e) {
            std::lock_guard<std::mutex> lock(p_->receiverMutex);
            p_->receiverError = QStringLiteral("接收停止：") + QString::fromUtf8(e.what());
        }
        p_->receiverRunning = false;
    });
}
} // 命名空间 rt 结束
