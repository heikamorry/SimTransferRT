#pragma once
#include <QByteArray>
#include <cstdint>
#include <optional>
#include <utility>

namespace rt {
struct BxPreview {
    QByteArray bytes;
    std::uint64_t completedUs;
    std::uint32_t frameId;
};

// 接收线程与 GUI 在 receiverMutex 保护下交换最新一帧 BX，慢预览不会累积一串待显示的大对象。
class BxPreviewQueue {
  public:
    void begin() {
        latest_.reset();
        nextUs_ = 0;
        state_ = State::Receiving;
    }

    void finish(bool fileTaskActive) {
        if (fileTaskActive)
            close();
        else
            state_ = State::Finishing;
    }

    void localActionStarted() {
        if (state_ == State::Finishing)
            close();
    }

    void close() {
        state_ = State::Closed;
        latest_.reset();
    }

    // 把被替换的缓冲区交回调用方，在解锁后再释放，缩短接收线程与 GUI 争锁的时间。
    void offer(std::optional<BxPreview> &frame) {
        if (state_ != State::Closed)
            latest_.swap(frame);
    }

    std::optional<BxPreview> take(std::uint64_t now, bool panelBusy, bool receiverRunning) {
        if (!latest_)
            return {};
        if (state_ == State::Finishing) {
            if (receiverRunning)
                return {};
        } else if (panelBusy || now < nextUs_)
            return {};
        // 正常接收时两次取出至少相隔 100 毫秒。结束会话时允许接收线程退出后直接取走最后一帧。
        nextUs_ = now + 100000;
        return std::exchange(latest_, std::nullopt);
    }

  private:
    enum class State {
        Closed,
        Receiving,
        Finishing
    };
    State state_ = State::Closed;
    std::optional<BxPreview> latest_;
    std::uint64_t nextUs_ = 0;
};
} // 命名空间 rt 结束
