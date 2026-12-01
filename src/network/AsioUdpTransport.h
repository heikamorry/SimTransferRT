#pragma once
#include "network/IUdpTransport.h"

namespace rt {
// 工厂参数选择同步发送或异步提交。上层统一持有 IUdpTransport，由发送线程驱动其完成和回收。
std::unique_ptr<IUdpTransport> makeAsioUdpTransport(bool async);
}
