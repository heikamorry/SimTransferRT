#include "v2/CpuAdvisor.h"
#include <algorithm>
#include <istream>
#include <map>
#include <ostream>
#include <set>
#include <utility>

namespace rt::v2::runner_detail {

bool TimingQuality::usable() const noexcept {
    return !lost && sampleCount >= 100 && gapCount >= 100 && sampleBad <= sampleCount &&
           gapBad <= gapCount;
}

bool TimingQuality::worseThan(const TimingQuality &baseline) const noexcept {
    if (lost)
        return true;
    if (!usable() || !baseline.usable())
        return false;
    const auto worse = [](auto count, auto bad, auto oldCount, auto oldBad) {
        const double expected = double(oldBad) * double(count) / double(oldCount);
        return bad >= 4 && double(bad) >= expected + 3 && double(bad) >= 1.5 * expected;
    };
    for (unsigned i = 0; i < roles.size(); ++i) {
        const auto &ref = baseline.roles[i];
        const auto &cur = roles[i];
        if (cur.count >= 100 && ref.count >= 100 &&
            (ref.bad ? worse(cur.count, cur.bad, ref.count, ref.bad)
                     : cur.bad >= 2 && double(cur.bad) * ref.count >= double(cur.count)))
            return true;
    }
    return worse(sampleCount, sampleBad, baseline.sampleCount, baseline.sampleBad) ||
           worse(gapCount, gapBad, baseline.gapCount, baseline.gapBad);
}

bool CpuHistory::blocked(unsigned worker, unsigned index, std::uint64_t now) const noexcept {
    return std::any_of(rejected.begin(), rejected.end(), [&](const RejectedChoice &r) {
        return r.role == worker && r.lane == index && r.until > now;
    });
}

void CpuHistory::reject(unsigned worker, unsigned index, std::uint64_t now) {
    rejected.erase(std::remove_if(rejected.begin(), rejected.end(), [&](const RejectedChoice &r) {
        return r.until <= now || (r.role == worker && r.lane == index);
    }), rejected.end());
    rejected.push_back({worker, index, now + 1800});
    verified = false;
    role = lane = 0;
}

bool readCpuHistory(std::istream &in, CpuProfileKey key, CpuHistory &target) {
    CpuHistory h;
    auto &q = h.baseline;
    std::uint64_t version = 0, fingerprint = 0, boot = 0, timestamp = 0, count = 0;
    if (!(in >> version >> fingerprint >> boot >> timestamp >> count >> h.windows >>
          q.sampleCount >> q.sampleBad >> q.gapCount >> q.gapBad) ||
        (version < 1 || version > 3) || fingerprint != key.fingerprint ||
        count != target.votes.size() || !count ||
        h.windows < 1 || h.windows > 3 || !q.usable() || q.sampleCount > (1ULL << 48) ||
        q.gapCount > (1ULL << 48) ||
        (key.bootSeconds > boot ? key.bootSeconds - boot : boot - key.bootSeconds) > 5 ||
        timestamp > key.nowSeconds || key.nowSeconds - timestamp > 6 * 3600)
        return false;
    if (version >= 2 && (!(in >> h.verified) || (h.verified && h.windows < 2)))
        return false;
    if (version == 3) {
        const auto valid = [count](unsigned role, unsigned lane) {
            return (!role && !lane) ||
                   ((role == 1 || role == 2 || role == 4) && lane && lane <= count);
        };
        unsigned size = 0;
        if (!(in >> h.role >> h.lane >> size) || !valid(h.role, h.lane) ||
            (h.verified && !h.role) || size > count * 3)
            return false;
        for (unsigned i = 0; i < size; ++i) {
            RejectedChoice item;
            if (!(in >> item.role >> item.lane >> item.until) || !item.role ||
                !valid(item.role, item.lane) || item.until > key.nowSeconds + 1800)
                return false;
            if (item.until > key.nowSeconds)
                h.rejected.push_back(item);
        }
        for (auto &role : q.roles)
            if (!(in >> role.count >> role.bad) || role.bad > role.count ||
                role.count > (1ULL << 48))
                return false;
    } else {
        // 旧版的整组方案没有按线程验证，允许继承观察数据，不直接迁移线程。
        h.verified = false;
    }
    h.votes.resize(target.votes.size());
    h.strength.resize(h.votes.size());
    for (std::size_t i = 0; i < h.votes.size(); ++i) {
        if (!(in >> h.votes[i] >> h.strength[i]) || h.votes[i] >= (1u << h.windows) ||
            h.strength[i] > CpuAdvisor::WindowSeconds * 3)
            return false;
    }
    in >> std::ws;
    if (!in.eof())
        return false;
    target = std::move(h);
    return true;
}

void writeCpuHistory(std::ostream &out, CpuProfileKey key, const CpuHistory &h) {
    const auto &q = h.baseline;
    out << "3 " << key.fingerprint << ' ' << key.bootSeconds << ' ' << key.nowSeconds << ' '
        << h.votes.size() << ' ' << h.windows << ' ' << q.sampleCount << ' ' << q.sampleBad << ' '
        << q.gapCount << ' ' << q.gapBad << ' ' << int(h.verified) << ' ' << h.role << ' '
        << h.lane << ' ' << h.rejected.size();
    for (const auto &item : h.rejected)
        out << ' ' << item.role << ' ' << item.lane << ' ' << item.until;
    for (const auto &role : q.roles)
        out << ' ' << role.count << ' ' << role.bad;
    out << '\n';
    for (std::size_t i = 0; i < h.votes.size(); ++i)
        out << h.votes[i] << ' ' << h.strength[i] << '\n';
}

CpuAdvisor::CpuAdvisor(std::vector<CpuLane> topology)
    : lanes_(std::move(topology)), interrupts_(lanes_.size()), busy_(lanes_.size()) {
    history_.votes.resize(lanes_.size());
    history_.strength.resize(lanes_.size());
}

bool CpuAdvisor::sample(const std::vector<CpuLoad> &loads) {
    if (loads.size() != lanes_.size() || loads.empty())
        return false;
    // 同性能等级内比较，避免简单按大核、小核的周期数排序。
    std::map<unsigned, std::vector<std::uint64_t>> groups;
    std::vector<std::uint64_t> all;
    for (std::size_t i = 0; i < loads.size(); ++i) {
        groups[lanes_[i].efficiency].push_back(loads[i].interruptCycles);
        all.push_back(loads[i].interruptCycles);
    }
    const auto median = [](auto &values) {
        const auto mid = values.begin() + values.size() / 2;
        std::nth_element(values.begin(), mid, values.end());
        return *mid;
    };
    const auto fallback = median(all);
    std::map<unsigned, std::uint64_t> typical;
    for (auto &[level, values] : groups)
        typical[level] = values.size() >= 4 ? median(values) : fallback;
    for (std::size_t i = 0; i < loads.size(); ++i) {
        const auto &load = loads[i];
        if (load.interruptCycles >= 1500000 &&
            load.interruptCycles / 3 > typical[lanes_[i].efficiency])
            ++interrupts_[i];
        if (load.busyPercent >= 90)
            ++busy_[i];
    }
    if (++seconds_ < WindowSeconds)
        return false;
    for (std::size_t i = 0; i < loads.size(); ++i) {
        const bool hot = interrupts_[i] >= 6 || busy_[i] >= 45;
        auto &vote = history_.votes[i];
        vote = ((vote << 1) | unsigned(hot)) & 7u;
        history_.strength[i] = 2 * interrupts_[i] + busy_[i];
        interrupts_[i] = busy_[i] = 0;
    }
    seconds_ = 0;
    history_.windows = std::min(3u, history_.windows + 1);
    return true;
}

bool CpuAdvisor::enoughCores() const {
    std::set<std::pair<unsigned, unsigned>> cores;
    for (const auto &cpu : lanes_)
        if (!cpu.parked)
            cores.emplace(cpu.group, cpu.core);
    return cores.size() >= 4;
}

void TimingOrigin::capture(const TimingInputs &inputs) {
    for (unsigned i = 0; i < inputs.size(); ++i) {
        counts[i] = inputs[i]->counts;
        incidents[i] = inputs[i]->incidents;
    }
}

bool CpuAdvisor::eligible(unsigned index) const {
    if (index >= lanes_.size() || history_.windows < 2 || !enoughCores())
        return false;
    const auto v = history_.votes[index];
    if (!(v & 1) || !(v & 6))
        return false;
    const auto &lane = lanes_[index];
    std::set<unsigned> peers;
    bool node = false;
    for (const auto &cpu : lanes_) {
        if (cpu.group != lane.group || cpu.id == lane.id || cpu.parked)
            continue;
        node |= cpu.node == lane.node;
        if (cpu.efficiency == lane.efficiency && cpu.core != lane.core)
            peers.insert(cpu.core);
    }
    // 即使 SMT 兄弟仍可用，也要留出至少两颗同档的其他活动物理核。
    return node && peers.size() >= 2;
}

TrialChoice CpuAdvisor::choose(const TimingInputs &inputs, const TimingOrigin &begin,
                               std::uint64_t now) const {
    TrialChoice best;
    const auto &q = history_.baseline;
    if (!q.usable() || (!q.sampleBad && !q.gapBad))
        return best;
    double bestScore = 0;
    for (unsigned r = 0; r < inputs.size(); ++r) {
        const auto role = 1u << r;
        const auto &w = *inputs[r];
        const auto &ref = q.roles[r];
        if (ref.count < 100 || ref.bad < 2 || (r == 2 && !q.gapBad) ||
            w.incidents < begin.incidents[r] || w.incidents - begin.incidents[r] > w.recent.size())
            continue;
        // 同一计划点的双路迟采不作为单核证据。另一侧记录溢出时放弃本轮推断。
        std::set<std::uint64_t> shared;
        if (r < 2) {
            const auto &peer = *inputs[1 - r];
            const auto first = begin.incidents[1 - r];
            if (peer.incidents < first || peer.incidents - first > peer.recent.size())
                continue;
            for (auto i = first; i < peer.incidents; ++i)
                shared.insert(peer.recent[i % peer.recent.size()].slotUs);
        }
        std::map<unsigned, unsigned> hits;
        for (auto i = begin.incidents[r]; i < w.incidents; ++i) {
            const auto &e = w.recent[i % w.recent.size()];
            // 同时到期的两包可能来自同一次停顿。业务计数不变，候选只计一次。
            if (shared.insert(e.slotUs).second)
                ++hits[e.cpu];
        }
        for (unsigned i = 0; i < lanes_.size(); ++i) {
            const auto cpu = lanes_[i].group * 64u + lanes_[i].logical;
            const auto pos = hits.find(cpu);
            if (pos == hits.end() || pos->second < 2 || cpu >= w.counts.size() || !eligible(i))
                continue;
            if (history_.blocked(role, i + 1, now))
                continue;
            const auto old = cpu < begin.counts[r].size() ? begin.counts[r][cpu] : 0;
            if (w.counts[cpu] < old + 30)
                continue;
            const auto count = w.counts[cpu] - old;
            const double rate = double(pos->second) / double(count);
            // 用命中次数和实际暴露量共同排序，避免把最常运行的核直接判作风险最高。
            if (rate < double(ref.bad) / double(ref.count))
                continue;
            const auto score = rate * pos->second;
            if (score > bestScore) {
                bestScore = score;
                best = {role, i + 1, count, pos->second};
            }
        }
    }
    return best;
}

bool CpuAdvisor::regression(const TimingQuality &current) noexcept {
    if (current.lost)
        return true;
    badWindows_ = current.worseThan(history_.baseline) ? badWindows_ + 1 : 0;
    return badWindows_ >= 2;
}
} // namespace rt::v2::runner_detail
