#pragma once
#include "protocol/ProtocolTypes.h"
#include <QImage>
#include <QWidget>
#include <memory>
#include <deque>

class QPainter;

namespace rt::ui {
class WaveView final : public QWidget {
  public:
    explicit WaveView(QWidget *parent = nullptr);
    ~WaveView() override;
    void showPayload(std::shared_ptr<const Bytes> bytes);
    void clear(QString message = {});
    void setSampleRateHz(int hz);
    void setMillivoltsPerDivision(double mv);
    void setFitFrame(bool fit);
    void setStreamOverview(bool overview);

    int sampleRateHz() const;

    bool isTimedReplay() const {
        return bool(history_);
    }

    bool isContinuousSimulation() const;
    bool replayEndSeen() const;
    // Continuous streams report the observed end sample (exclusive).
    std::uint64_t totalSamples() const;
    std::uint64_t receivedSampleCount() const;
    std::uint64_t historyFirstSample() const;
    std::size_t sampleCount() const;
    float millivoltsAt(std::size_t index) const;
    QRectF plotRect() const;
    QPointF signalAt(QPointF pixel) const;
    double voltagePerDivision() const;
    double millisecondsPerDivision() const;

    double zoomFactor() const {
        return zoom_;
    }
    bool isManualView() const {
        return manualSpanMs_ > 0;
    }

    void resetZoom();

    const QString &payloadStatus() const {
        return status_;
    }

  protected:
    void paintEvent(QPaintEvent *) override;
    void wheelEvent(QWheelEvent *) override;
    void mouseDoubleClickEvent(QMouseEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;

  private:
    void invalidate();
    void drawScope(QPainter &p) const;
    struct TimedHistory;
    struct Axes;
    Axes axes() const;
    void forgetStream();
    std::unique_ptr<TimedHistory> history_;
    std::deque<std::uint64_t> retiredStreams_;
    double zoom_ = 1;
    double manualSpanMs_ = 0, manualLeftMs_ = 0, manualXDiv_ = 0, centerMv_ = 0;
    bool dragging_ = false;
    bool resumeOnClick_ = false;
    QPointF previousDrag_;

    int sampleRateHz_ = 2000;
    double millivoltsPerDivision_ = 0.1;
    bool fitFrame_ = true;
    bool streamOverview_ = false;
    std::shared_ptr<const Bytes> payload_;
    std::vector<float> samples_;
    std::size_t invalidCount_ = 0;
    float minimum_ = 0, maximum_ = 0;
    QString status_;
    QImage raster_;
};
} // namespace rt::ui
