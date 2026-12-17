#pragma once
#include "protocol/ProtocolTypes.h"
#include <array>
#include <deque>
#include <functional>
#include <optional>

namespace rt::aurora {
constexpr std::size_t MaxBxReplyBytes = 16384;
enum class HandleStatus : std::uint8_t {
    Valid = 1,
    Missing = 2,
    Disabled = 4
};

struct Tool {
    std::uint8_t handle = 0;
    HandleStatus status = HandleStatus::Disabled;
    std::array<float, 4> quaternion{}; // 四元数分量依次为 w、x、y、z，仅 Valid 工具记录提供有效姿态。
    std::array<float, 3> positionMm{};
    float quality = 0; // 厂商定义的质量指标。5 自由度工具报告零，数值不可直接解释为概率或定位精度。
    std::uint32_t portStatus = 0;
    std::uint32_t frameNumber = 0;
    bool transformUsable() const noexcept;
};

struct Reply {
    std::vector<Tool> tools;
    std::uint16_t systemStatus = 0;
};

// 保存一条 BX 回复中状态为 Valid 的位置。Missing 和 Disabled 记录只反映工具状态，没有可供输出的坐标。
struct BxPosition {
    std::uint8_t handle = 0;
    std::array<float, 3> positionMm{};
    std::uint32_t portStatus = 0;
    std::uint32_t frameNumber = 0;
};

struct BxScanStats {
    std::uint64_t frames = 0;
    std::uint64_t valid = 0;
    std::uint64_t missing = 0;
    std::uint64_t disabled = 0;
};

// 按原顺序扫描直接串接的标准 BX 回复，各回复间无私有头或分隔符。遇到截断、CRC 错误、重复句柄、
// 未知状态或尾部杂字节时，异常带上字节偏移。
// 每个 Valid 工具按帧序和工具序触发一次 onValid。若传入 lastReply，最后一帧还会用 decodeBx 完整解码。
// 解析前及每隔最多 1024 帧调用 checkpoint，无有效位置的帧也计数，调用方可在回调中抛出取消异常。
void scanBxSequence(const std::uint8_t *, std::size_t,
                    const std::function<void(const BxPosition &)> &onValid, BxScanStats &,
                    Reply *lastReply = nullptr, const std::function<void()> &checkpoint = {});
constexpr std::size_t SingleToolBxSize = 53;
// 模型顶点映射成每条回复一个有效工具。固定 53 字节布局可直接写入输出，避免为大量顶点逐帧创建向量。
// 参考样本验证它与通用 encodeBx 的结果逐字节一致。
std::array<std::uint8_t, SingleToolBxSize>
encodeSingleValidTool(std::uint8_t handle, const std::array<float, 3> &positionMm,
                      std::uint32_t frameNumber, std::uint32_t portStatus = 0x31,
                      const std::array<float, 4> &quaternion = {1, 0, 0, 0}, float indicator = 0,
                      std::uint16_t systemStatus = 0);
std::uint16_t crc16(const std::uint8_t *, std::size_t) noexcept;
Reply decodeBx(const std::uint8_t *, std::size_t);

inline Reply decodeBx(const Bytes &b) {
    return decodeBx(b.data(), b.size());
}

Bytes encodeBx(const Reply &);
// 计算将局部 +Z 轴旋转到从原点指向该全局毫米坐标的方向所需的单位四元数，按 WXYZ 排列。
// 非有限坐标或长度小于 1e-9 mm 的向量没有可用姿态。
std::optional<std::array<double, 4>>
quaternionFromPosition(const std::array<float, 3> &positionMm) noexcept;
// 模拟源可直接保留生成的工具记录，只在构造传输负载时编码一次。
Reply generateSimulatedReply(std::size_t toolCount, std::uint32_t sourceFrame);
Bytes generateSample(std::size_t toolCount, std::uint32_t sourceFrame);
std::string asciiCommand(const std::string &command, const std::string &parameters = {});
std::string decodeAsciiReply(const Bytes &); // 校验末尾回车及 CRC16，返回去掉校验字段和终止符的正文。
enum class EventKind {
    Bx,
    Error,
    Reset,
    Ascii
};

struct StreamEvent {
    EventKind kind = EventKind::Bx;
    Reply reply;
    Bytes bytes;
    std::string text;
};

// 增量接收任意长度的字节块。二进制 BX 按长度定界，正文中的回车是合法数据。
// 遇到损坏输入时在受限缓冲区内重新寻找边界。
class StreamDecoder {
  public:
    void feed(const std::uint8_t *, std::size_t);
    bool pop(StreamEvent &);
    void reset();

    std::uint64_t rejected() const noexcept {
        return rejected_;
    }

    std::uint64_t discardedEvents() const noexcept {
        return discardedEvents_;
    }

    std::size_t buffered() const noexcept {
        return buffer_.size();
    }

  private:
    Bytes buffer_;
    std::deque<StreamEvent> events_;
    std::uint64_t rejected_ = 0;
    std::uint64_t discardedEvents_ = 0;
    void parse();
    void pushEvent(StreamEvent);
};
} // 命名空间 rt::aurora 结束
