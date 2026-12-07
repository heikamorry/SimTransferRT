#include "ui/WaveView.h"
#include "protocol/PacketCodec.h"
#include "sources/EpTestPattern.h"
#include "sources/EpReplayChunk.h"
#include <QPainter>
#include <QPainterPath>
#include <QtMath>
#include <QWheelEvent>
#include <QMouseEvent>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <array>
#include <bitset>
#include <map>

namespace rt::ui {
namespace {
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
              "EP replay requires IEEE-754 binary32");
constexpr double referenceMillisecondsPerDivision = 40;
constexpr int divisionsAboveZero = 2;

float readSample(const std::uint8_t *data) {
    const auto bits = readLe32(data);
    float sample;
    std::memcpy(&sample, &bits, sizeof(sample));
    return sample;
}

QString displayNumber(double n) {
    return QString::number(n, 'g', 5);
}

// Keep intervals on a 1-2-5 series anchored at the reference ECG grid.
double timeDivision(double minimumMs) {
    const double decade =
        referenceMillisecondsPerDivision *
        std::pow(10.0, std::floor(std::log10(minimumMs / referenceMillisecondsPerDivision)));
    if (minimumMs <= decade)
        return decade;
    if (minimumMs <= 2 * decade)
        return 2 * decade;
    if (minimumMs <= 5 * decade)
        return 5 * decade;
    return 10 * decade;
}

void drawTrace(QPainter &p, const QRectF &plot, const float *samples, std::size_t count,
               const std::size_t *indices, double samplePixels, double xOffset, double center,
               double halfRange) {
    const double pixelsPerMv = plot.height() / (2 * halfRange);
    QPainterPath path;
    QPolygonF isolated;
    auto screen = [&](double x, double mv) {
        return QPointF(plot.left() + xOffset + x, plot.center().y() - (mv - center) * pixelsPerMv);
    };
    // Clip in mV before giving coordinates to Qt. Even a finite binary32 can be far off scale.
    auto segment = [&](double x0, double v0, double x1, double v1) {
        const double low = center - halfRange, high = center + halfRange;
        if (std::min(v0, v1) > high || std::max(v0, v1) < low)
            return;
        const double a = std::clamp(v0, low, high);
        const double b = std::clamp(v1, low, high);
        const double dx = x1 - x0;
        const QPointF start = screen(a == v0 ? x0 : x0 + dx * ((a - v0) / (v1 - v0)), a);
        const QPointF end = screen(b == v1 ? x1 : x0 + dx * ((b - v0) / (v1 - v0)), b);
        if (path.isEmpty() || path.currentPosition() != start)
            path.moveTo(start);
        path.lineTo(end);
    };
    p.save();
    p.setClipRect(plot.adjusted(-1, -1, 1, 1));
    p.setPen(QPen(QColor("#b5f553"), 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setRenderHint(QPainter::Antialiasing);
    // Short frames use every original vertex. For visually dense frames the vertical trace in
    // one device-pixel column is the interval between its true extrema. Visit every sample and
    // join columns using their real first/last values, splitting runs exactly at missing values.
    const double dpr = p.device()->devicePixelRatioF();
    const bool dense = count > 4096 && samplePixels * dpr < 0.25;
    auto position = [&](std::size_t i) {
        return (indices ? indices[i] : i) * samplePixels;
    };
    for (std::size_t i = 0; i < count;) {
        if (!std::isfinite(samples[i])) {
            ++i;
            continue;
        }
        const auto first = i;
        double previousX = position(i);
        double previousValue = samples[i];
        while (i < count && std::isfinite(samples[i])) {
            double x = position(i);
            const double value = samples[i++];
            double last = value;
            if (dense) {
                const auto column = std::floor(x * dpr);
                x = column / dpr;
                double lo = value, hi = value;
                while (i < count && std::isfinite(samples[i]) &&
                       std::floor(position(i) * dpr) == column) {
                    last = samples[i++];
                    lo = std::min(lo, last);
                    hi = std::max(hi, last);
                }
                segment(x, lo, x, hi);
            }
            segment(previousX, previousValue, x, value);
            previousX = x;
            previousValue = last;
        }
        if (i == first + 1 && std::abs(previousValue - center) <= halfRange)
            isolated.append(screen(previousX, previousValue));
    }
    p.drawPath(path);
    p.setPen(QPen(QColor("#b5f553"), 3, Qt::SolidLine, Qt::RoundCap));
    p.drawPoints(isolated);
    p.restore();
}
} // namespace

// Pages are allocated only on arrival. A missing time interval costs no sample storage. Groups
// cache the extrema of fully received data for overview painting at sub-pixel resolution.
struct WaveView::TimedHistory {
    static constexpr std::size_t pageSize = 256, groupSize = 16, capacity = 524288;

    struct Group {
        unsigned finite = 0, low = 0, high = 0;
    };

    struct Page {
        std::array<float, pageSize> values;
        std::bitset<pageSize> present;
        std::array<Group, pageSize / groupSize> groups{};
        unsigned invalid = 0;
        float min = std::numeric_limits<float>::infinity(), max = -min;

        Page() {
            values.fill(std::numeric_limits<float>::quiet_NaN());
        }
    };

    std::map<std::uint64_t, Page> pages;
    std::uint64_t id, total, first = 0, end = 0;
    int rate;
    std::size_t received = 0, invalid = 0;
    bool eof = false;

    explicit TimedHistory(const ep::ReplayChunk &chunk)
        : id(chunk.streamId), total(chunk.totalSamples), rate(int(chunk.sampleRateHz)) {}

    bool insert(const ep::ReplayChunk &chunk) {
        const auto chunkEnd = chunk.firstSample + chunk.sampleCount;
        end = std::max(end, chunkEnd);
        // Drop whole pages so the indexed history stays bounded even after a jump in the source.
        first = end > capacity ? ((end - capacity + pageSize - 1) / pageSize) * pageSize : 0;
        while (!pages.empty() && pages.begin()->first < first / pageSize) {
            const auto &page = pages.begin()->second;
            received -= page.present.count();
            invalid -= page.invalid;
            pages.erase(pages.begin());
        }
        eof |= chunk.isLast();
        bool changed = false;
        for (auto i = std::max(first, chunk.firstSample); i < chunkEnd;) {
            auto &page = pages[i / pageSize];
            auto k = unsigned(i % pageSize);
            do {
                if (!page.present[k]) {
                    page.present.set(k);
                    changed = true;
                    ++received;
                    const float v = readSample(chunk.payload + (i - chunk.firstSample) * 4);
                    page.values[k] = v;
                    if (std::isfinite(v)) {
                        page.min = std::min(page.min, v);
                        page.max = std::max(page.max, v);
                        auto &g = page.groups[k / groupSize];
                        if (!g.finite || v < page.values[g.low])
                            g.low = k;
                        if (!g.finite || v > page.values[g.high])
                            g.high = k;
                        ++g.finite;
                    } else {
                        ++page.invalid;
                        ++invalid;
                    }
                }
                ++i;
                ++k;
            } while (i < chunkEnd && k != pageSize);
        }
        return changed;
    }

    // Every emitted vertex retains its original index. Only fold a complete finite group when
    // all sixteen samples occupy less than one device pixel; missing and invalid samples split
    // paths.
    void visible(std::size_t begin, std::size_t stop, bool fold, std::vector<float> &out,
                 std::vector<std::size_t> &indices) const {
        const auto from = first + begin, to = first + stop;
        auto cursor = from;
        auto add = [&](std::uint64_t i, float v) {
            out.push_back(v);
            indices.push_back(std::size_t(i - from));
        };
        for (auto it = pages.lower_bound(from / pageSize); it != pages.end(); ++it) {
            const auto base = it->first * pageSize;
            if (base >= to)
                break;
            const auto &page = it->second;
            if (base > cursor)
                add(cursor, std::numeric_limits<float>::quiet_NaN());
            auto k = unsigned(cursor > base ? cursor - base : 0);
            const auto n = unsigned(std::min<std::uint64_t>(pageSize, to - base));
            while (k < n) {
                const auto &g = page.groups[k / groupSize];
                if (fold && k % groupSize == 0 && k + groupSize <= n && g.finite == groupSize) {
                    const std::array<unsigned, 4> picks{k, std::min(g.low, g.high),
                                                        std::max(g.low, g.high),
                                                        k + unsigned(groupSize) - 1};
                    unsigned previous = pageSize;
                    for (auto pick : picks) {
                        if (pick != previous)
                            add(base + pick, page.values[pick]);
                        previous = pick;
                    }
                    k += groupSize;
                } else {
                    add(base + k, page.values[k]);
                    ++k;
                }
            }
            cursor = base + n;
        }
    }
};

struct WaveView::Axes {
    QRectF plot;
    double left, span, halfRange, center, xDiv, yDiv;
};

WaveView::WaveView(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("v2Waveform"));
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(240, 178);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setCursor(Qt::OpenHandCursor);
    setToolTip(QStringLiteral("滚轮以指针处为中心缩放时间和电压；左键拖动平移；双击复位"));
}

WaveView::~WaveView() = default;

bool WaveView::replayEndSeen() const {
    return history_ && history_->eof;
}

int WaveView::sampleRateHz() const {
    return history_ ? history_->rate : sampleRateHz_;
}

bool WaveView::isContinuousSimulation() const {
    return history_ && history_->total == ep::OpenEndedSamples;
}

std::uint64_t WaveView::totalSamples() const {
    if (isContinuousSimulation())
        return history_->end;
    return history_ ? history_->total : sampleCount();
}

std::uint64_t WaveView::receivedSampleCount() const {
    return history_ ? history_->received : samples_.size();
}

std::uint64_t WaveView::historyFirstSample() const {
    return history_ ? history_->first : 0;
}

std::size_t WaveView::sampleCount() const {
    return history_ ? std::size_t(history_->end - history_->first) : samples_.size();
}

float WaveView::millivoltsAt(std::size_t index) const {
    if (!history_)
        return samples_.at(index);
    if (index >= sampleCount())
        throw std::out_of_range("EP sample index");
    const auto absolute = history_->first + index;
    const auto it = history_->pages.find(absolute / TimedHistory::pageSize);
    return it == history_->pages.end() ? std::numeric_limits<float>::quiet_NaN()
                                       : it->second.values[absolute % TimedHistory::pageSize];
}

void WaveView::forgetStream() {
    if (history_) {
        retiredStreams_.push_back(history_->id);
        if (retiredStreams_.size() > 16)
            retiredStreams_.pop_front();
        history_.reset();
    }
}

void WaveView::invalidate() {
    raster_ = {};
    update();
}

void WaveView::clear(QString message) {
    if (!history_ && !payload_ && samples_.empty() && retiredStreams_.empty() &&
        status_ == message && !manualSpanMs_)
        return;
    history_.reset();
    retiredStreams_.clear();
    resetZoom();
    payload_.reset();
    samples_.clear();
    invalidCount_ = 0;
    status_ = std::move(message);
    invalidate();
}

void WaveView::showPayload(std::shared_ptr<const Bytes> bytes) {
    if (!bytes || bytes->empty()) {
        clear(QStringLiteral("电生理帧为空"));
        return;
    }
    if (bytes == payload_ || (payload_ && *bytes == *payload_))
        return;
    ep::ReplayChunk chunk;
    const auto kind = ep::decodeReplayChunk(*bytes, chunk);
    if (kind == ep::ChunkKind::Invalid) {
        if (!history_)
            clear();
        status_ = QStringLiteral("电生理回放块头或长度无效");
        invalidate();
        return;
    }
    if (kind == ep::ChunkKind::Timed) {
        if (!history_ || history_->id != chunk.streamId) {
            if (std::find(retiredStreams_.begin(), retiredStreams_.end(), chunk.streamId) !=
                retiredStreams_.end())
                return;
            forgetStream();
            history_ = std::make_unique<TimedHistory>(chunk);
            samples_.clear();
            resetZoom();
        }
        if (history_->total != chunk.totalSamples || history_->rate != int(chunk.sampleRateHz)) {
            status_ = QStringLiteral("同一回放的总点数或采样率发生变化，已忽略此块");
            invalidate();
            return;
        }
        payload_ = std::move(bytes);
        const auto oldFirst = history_->first;
        if (!history_->insert(chunk))
            return;
        if (manualSpanMs_ && history_->first != oldFirst) {
            manualLeftMs_ = std::max(0.0, manualLeftMs_ - (history_->first - oldFirst) * 1000.0 /
                                                              history_->rate);
        }
        const auto missing = sampleCount() - history_->received;
        status_.clear();
        if (missing)
            status_ = QStringLiteral("缺 %1 点").arg(missing);
        if (history_->invalid) {
            if (!status_.isEmpty())
                status_ += QStringLiteral("，");
            status_ += QStringLiteral("%1 个无效点已断线").arg(history_->invalid);
        }
        invalidate();
        return;
    }
    if (history_) {
        forgetStream();
        resetZoom();
    }
    payload_ = std::move(bytes);
    samples_.clear();
    status_.clear();
    invalidCount_ = 0;
    if (isSimulatedEpPattern(*payload_)) {
        status_ = QStringLiteral("模拟测试字节，请选择 float32 回放文件");
    } else if (payload_->size() % sizeof(float) != 0) {
        status_ =
            QStringLiteral("帧长 %1 字节，无法解析为完整的 float32 采样点").arg(payload_->size());
    } else {
        samples_.resize(payload_->size() / sizeof(float));
        minimum_ = std::numeric_limits<float>::infinity();
        maximum_ = -minimum_;
        for (std::size_t i = 0; i < samples_.size(); ++i) {
            const float value = readSample(payload_->data() + i * sizeof(float));
            samples_[i] = value;
            if (std::isfinite(value)) {
                minimum_ = std::min(minimum_, value);
                maximum_ = std::max(maximum_, value);
            } else {
                ++invalidCount_;
            }
        }
        if (invalidCount_ == samples_.size())
            status_ = QStringLiteral("全部 %1 个采样点均为 NaN 或无穷值").arg(invalidCount_);
        else if (invalidCount_)
            status_ = QStringLiteral("%1 个无效点已断线").arg(invalidCount_);
    }
    invalidate();
}

void WaveView::setSampleRateHz(int hz) {
    if (hz > 0 && hz != sampleRateHz_) {
        sampleRateHz_ = hz;
        if (history_)
            return; // Timed blocks carry the calibrated recording frequency.
        resetZoom();
        invalidate();
    }
}

void WaveView::setMillivoltsPerDivision(double mv) {
    if (std::isfinite(mv) && mv > 0 && mv != millivoltsPerDivision_) {
        millivoltsPerDivision_ = mv;
        resetZoom();
        invalidate();
    }
}

void WaveView::setFitFrame(bool fit) {
    if (fitFrame_ != fit) {
        fitFrame_ = fit;
        resetZoom();
        invalidate();
    }
}

void WaveView::setStreamOverview(bool overview) {
    if (streamOverview_ != overview) {
        streamOverview_ = overview;
        resetZoom();
        invalidate();
    }
}

void WaveView::resetZoom() {
    zoom_ = 1;
    manualSpanMs_ = manualLeftMs_ = manualXDiv_ = centerMv_ = 0;
    dragging_ = false;
    resumeOnClick_ = false;
    setCursor(Qt::OpenHandCursor);
    invalidate();
}

void WaveView::paintEvent(QPaintEvent *) {
    QPainter dst(this);
    const qreal dpr = devicePixelRatioF();
    const QSize pixels(qCeil(width() * dpr), qCeil(height() * dpr));
    if (qint64(pixels.width()) * pixels.height() > 2048LL * 2048) {
        drawScope(dst);
        return;
    }
    if (raster_.size() != pixels || raster_.devicePixelRatioF() != dpr) {
        raster_ = QImage(pixels, QImage::Format_RGB32);
        if (raster_.isNull()) {
            drawScope(dst);
            return;
        }
        raster_.setDevicePixelRatio(dpr);
        QPainter rasterPainter(&raster_);
        drawScope(rasterPainter);
    }
    dst.drawImage(QPointF(0, 0), raster_);
}

QRectF WaveView::plotRect() const {
    const QFontMetrics fm(font());
    const int left = std::max(50, fm.horizontalAdvance(QStringLiteral("-0.000000e+00")) + 10);
    return QRectF(rect()).adjusted(left, fm.height() + 15, -16, -(2 * fm.height() + 13));
}

WaveView::Axes WaveView::axes() const {
    Axes a{};
    a.plot = plotRect();
    a.center = centerMv_;
    a.halfRange = float(millivoltsPerDivision_ * divisionsAboveZero) / zoom_;
    a.yDiv = a.halfRange / divisionsAboveZero;
    const double duration = sampleCount() ? (sampleCount() - 1) * 1000.0 / sampleRateHz() : 0;
    if (manualSpanMs_ > 0) {
        a.left = manualLeftMs_;
        a.span = manualSpanMs_;
        a.xDiv = manualXDiv_;
    } else if (history_) {
        const double totalMs = (totalSamples() - history_->first - 1) * 1000.0 / sampleRateHz();
        const bool full = streamOverview_ || history_->eof;
        const double followMs = isContinuousSimulation() ? 1000.0 : std::min(1000.0, totalMs);
        a.span = std::max(1000.0 / sampleRateHz(), full ? totalMs : followMs);
        a.left = full ? 0 : std::max(0.0, duration - a.span);
        a.xDiv = timeDivision(a.span / 5);
    } else {
        const double yStep = std::max(1.0, a.plot.height() / (2 * divisionsAboveZero));
        const double width = std::max(1.0, a.plot.width());
        a.xDiv = fitFrame_ ? (duration > 0 ? timeDivision(duration / 5)
                                           : referenceMillisecondsPerDivision)
                           : timeDivision(std::max(referenceMillisecondsPerDivision,
                                                   duration * yStep / width));
        a.span = fitFrame_ ? a.xDiv * (duration > 0 ? std::ceil(duration / a.xDiv) : 5)
                           : a.xDiv * width / yStep;
    }
    return a;
}

double WaveView::voltagePerDivision() const {
    return axes().yDiv;
}

double WaveView::millisecondsPerDivision() const {
    return axes().xDiv;
}

QPointF WaveView::signalAt(QPointF pixel) const {
    const auto a = axes();
    const double origin = historyFirstSample() * 1000.0 / sampleRateHz();
    return {origin + a.left + (pixel.x() - a.plot.left()) / a.plot.width() * a.span,
            a.center + (a.plot.center().y() - pixel.y()) / a.plot.height() * 2 * a.halfRange};
}

void WaveView::wheelEvent(QWheelEvent *event) {
    const auto a = axes();
    if (!sampleCount() || !a.plot.contains(event->position())) {
        event->ignore();
        return;
    }
    const double turns =
        event->angleDelta().y() ? event->angleDelta().y() / 120.0 : event->pixelDelta().y() / 100.0;
    if (turns == 0) {
        event->ignore();
        return;
    }
    const double fullMs = std::max(1000.0, (totalSamples() - historyFirstSample() - 1) * 1000.0 / sampleRateHz());
    const double multiplier = std::pow(1.32, std::clamp(turns, -32., 32.));
    // At either limit keep the time and voltage scales coupled.
    const double maxZoom =
        std::max(zoom_, std::min(1048576.0, zoom_ * a.span * sampleRateHz() / 1000.));
    const double minZoom = std::min(zoom_, std::max(1.0 / 1048576., zoom_ * a.span / (2 * fullMs)));
    const double next = std::clamp(zoom_ * multiplier, minZoom, maxZoom);
    const double ratio = zoom_ / next;
    const double fx = (event->position().x() - a.plot.left()) / a.plot.width();
    const double fy = (a.plot.center().y() - event->position().y()) / a.plot.height();
    manualSpanMs_ = a.span * ratio;
    manualXDiv_ = a.xDiv * ratio;
    manualLeftMs_ = a.left + fx * (a.span - manualSpanMs_);
    centerMv_ = a.center + fy * 2 * a.halfRange * (1 - ratio);
    zoom_ = next;
    invalidate();
    event->accept();
}

void WaveView::mousePressEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && sampleCount() &&
        plotRect().contains(event->position())) {
        // Capture the visible axes on press. New blocks can arrive before the first move.
        resumeOnClick_ = manualSpanMs_ == 0;
        if (resumeOnClick_) {
            const auto a = axes();
            manualSpanMs_ = a.span;
            manualLeftMs_ = a.left;
            manualXDiv_ = a.xDiv;
        }
        dragging_ = true;
        previousDrag_ = event->position();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
    } else
        QWidget::mousePressEvent(event);
}

void WaveView::mouseMoveEvent(QMouseEvent *event) {
    if (!dragging_) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    const auto a = axes();
    const QPointF shift = event->position() - previousDrag_;
    if (!shift.isNull()) {
        resumeOnClick_ = false;
        const double endMs = (sampleCount() ? sampleCount() - 1 : 0) * 1000.0 / sampleRateHz();
        manualSpanMs_ = a.span;
        manualXDiv_ = a.xDiv;
        // Allow an unzoomed trace to move too, keeping a sample in the viewport at either end.
        manualLeftMs_ = std::clamp(a.left - shift.x() * a.span / a.plot.width(), -a.span / 2,
                                   std::max(0.0, endMs - a.span / 2));
        centerMv_ = a.center + shift.y() * (2 * a.halfRange) / a.plot.height();
        previousDrag_ = event->position();
        invalidate();
    }
    event->accept();
}

void WaveView::mouseReleaseEvent(QMouseEvent *event) {
    if (dragging_ && event->button() == Qt::LeftButton) {
        dragging_ = false;
        if (resumeOnClick_)
            resetZoom();
        setCursor(Qt::OpenHandCursor);
        event->accept();
    } else
        QWidget::mouseReleaseEvent(event);
}

void WaveView::mouseDoubleClickEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && plotRect().contains(event->position())) {
        resetZoom();
        event->accept();
    } else
        QWidget::mouseDoubleClickEvent(event);
}

void WaveView::drawScope(QPainter &p) const {
    const QColor background("#091311"), muted("#a3bdb4"), warning("#ffcf80");
    p.fillRect(rect(), background);
    p.setFont(font());
    const QFontMetrics fm(p.font());
    const int line = fm.height();
    const auto a = axes();
    const auto plot = a.plot;
    if (plot.height() < 12 || plot.width() < 16)
        return;

    const auto count = sampleCount();
    float minimum = minimum_, maximum = maximum_;
    bool finite = invalidCount_ < samples_.size();
    QString heading;
    if (history_) {
        minimum = std::numeric_limits<float>::infinity();
        maximum = -minimum;
        for (const auto &entry : history_->pages) {
            minimum = std::min(minimum, entry.second.min);
            maximum = std::max(maximum, entry.second.max);
        }
        finite = history_->invalid < history_->received;
        if (isContinuousSimulation())
            heading = QStringLiteral("连续采样   ·   窗口内已收 %1 点   ·   %2 Hz")
                          .arg(history_->received).arg(history_->rate);
        else
            heading = QStringLiteral("%1   ·   已收 %2 点   ·   记录 %3 点   ·   %4 Hz")
                          .arg(history_->eof ? QStringLiteral("末块已到") : QStringLiteral("接收中"))
                          .arg(history_->received)
                          .arg(history_->total)
                          .arg(history_->rate);
        if (history_->first)
            heading += QStringLiteral("   ·   显示最近 %1 点").arg(count);
    } else if (finite) {
        heading = QStringLiteral("%1 点   ·   %2 至 %3 mV   ·   首末点 %4 ms")
                      .arg(count)
                      .arg(displayNumber(minimum), displayNumber(maximum),
                           displayNumber((count - 1) * 1000.0 / sampleRateHz()));
    } else
        heading = QStringLiteral("电生理波形");

    p.setPen(muted);
    p.drawText(QRectF(9, 4, width() - 18, line + 2), Qt::AlignVCenter | Qt::AlignLeft,
               fm.elidedText(heading, Qt::ElideRight, width() - 18));
    p.fillRect(plot, QColor("#091a16"));
    const QColor grid("#233c33"), major("#38574a");
    const double bottom = a.center - a.halfRange;
    const double firstMv = std::ceil(bottom / a.yDiv - 1e-10) * a.yDiv;
    for (int i = 0; i <= 2 * divisionsAboveZero; ++i) {
        const double mv = firstMv + i * a.yDiv;
        const double y = plot.bottom() - (mv - bottom) / (2 * a.halfRange) * plot.height();
        if (y < plot.top() - .01)
            break;
        p.setPen(std::abs(mv) < a.yDiv * 1e-8 ? QColor("#567b68") : grid);
        p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
        p.setPen(muted);
        p.drawText(QRectF(0, y - line / 2., plot.left() - 7, line),
                   Qt::AlignVCenter | Qt::AlignRight,
                   displayNumber(std::abs(mv) < a.yDiv * 1e-8 ? 0 : mv));
    }

    const double origin = historyFirstSample() * 1000.0 / sampleRateHz();
    // Do plotting math relative to retained history, even when the absolute sample index is large.
    double offset = std::fmod(-std::fmod(origin, a.xDiv) - std::fmod(a.left, a.xDiv), a.xDiv);
    if (offset < -1e-9 * a.xDiv)
        offset += a.xDiv;
    double previousLabelRight = -1;
    const int ticks = int(std::ceil(a.span / a.xDiv));
    for (int i = 0; i <= ticks; ++i) {
        const double t = offset + i * a.xDiv;
        if (t > a.span + 1e-9 * a.xDiv)
            break;
        const double x = plot.left() + t / a.span * plot.width();
        p.setPen(i % 5 == 0 ? major : grid);
        p.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
        const auto label = QString::number(origin + a.left + t, 'g', 9);
        const int labelWidth = fm.horizontalAdvance(label) + 4;
        const double labelX = std::min(x - labelWidth / 2., double(width() - labelWidth - 2));
        if (labelX >= previousLabelRight + 4) {
            p.setPen(muted);
            p.drawText(QRectF(labelX, plot.bottom() + 2, labelWidth, line), Qt::AlignCenter, label);
            previousLabelRight = labelX + labelWidth;
        }
    }
    if (finite) {
        const double period = 1000.0 / sampleRateHz();
        // One neighbour on each side preserves lines crossing the viewport boundary.
        const auto begin =
            std::size_t(std::clamp(std::floor(a.left / period) - 1, 0., double(count)));
        const auto stop =
            std::size_t(std::clamp(std::ceil((a.left + a.span) / period) + 2, 0., double(count)));
        if (begin < stop) {
            const double step = plot.width() * period / a.span;
            const double x = (begin * period - a.left) / a.span * plot.width();
            if (history_) {
                std::vector<float> values;
                std::vector<std::size_t> indices;
                history_->visible(
                    begin, stop,
                    TimedHistory::groupSize * step * p.device()->devicePixelRatioF() <= 1, values,
                    indices);
                drawTrace(p, plot, values.data(), values.size(), indices.data(), step, x, a.center,
                          a.halfRange);
            } else {
                drawTrace(p, plot, samples_.data() + begin, stop - begin, nullptr, step, x,
                          a.center, a.halfRange);
            }
        }
    } else {
        p.setPen(status_.isEmpty() ? muted : warning);
        p.drawText(plot.adjusted(6, 0, -6, 0), Qt::AlignCenter | Qt::TextWordWrap,
                   status_.isEmpty() ? QStringLiteral("等待电生理采样数据") : status_);
    }
    const QString mode = manualSpanMs_ ? QStringLiteral("手动视图")
                         : history_
                             ? (streamOverview_ || history_->eof ? QStringLiteral("全程概览")
                                                                 : QStringLiteral("跟随最新"))
                         : fitFrame_ ? QStringLiteral("整帧展开")
                                     : QStringLiteral("等比方格");
    QString legend = QStringLiteral("%1   ·   横轴 %2 ms/格   ·   纵轴 %3 mV/格")
                         .arg(mode, displayNumber(a.xDiv), displayNumber(a.yDiv));
    const bool overRange =
        finite && (minimum < a.center - a.halfRange || maximum > a.center + a.halfRange);
    if (overRange)
        legend += QStringLiteral("   ·   幅值超出量程");
    if (finite && !status_.isEmpty())
        legend += QStringLiteral("   ·   ") + status_;
    p.setPen(overRange || (finite && !status_.isEmpty()) ? warning : muted);
    p.drawText(QRectF(9, height() - line - 4, width() - 18, line), Qt::AlignVCenter | Qt::AlignLeft,
               fm.elidedText(legend, Qt::ElideRight, width() - 18));
}
} // namespace rt::ui
