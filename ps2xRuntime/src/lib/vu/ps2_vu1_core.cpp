#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <ps2_log.h>

#if defined(__SSE4_1__)
#include <xmmintrin.h>
#endif

#include "ps2_vu1_aot_thaw.inl"

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    inline bool isUpperNop(uint32_t upper)
    {
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        if (op < 0x3Cu)
            return false;
        const uint8_t specialOp = static_cast<uint8_t>((upper & 0x3u) | ((upper >> 4) & 0x7Cu));
        return specialOp == 0x2Fu || specialOp == 0x30u;
    }

    template <typename XgkickState>
    inline void resetXgkickState(XgkickState &xg)
    {
        xg.sourceAddress = 0u;
        xg.totalBytes = 0u;
        xg.copiedBytes = 0u;
        xg.currentTagEnd = 0u;
        xg.cycleCredit = 0u;
        xg.issueCycle = 0u;
        xg.active = false;
        xg.currentTagEop = false;
    }

    struct ActivePipelineMasks
    {
        const VU1Interpreter *owner = nullptr;
        uint32_t flag = 0u;
        uint32_t efu = 0u;
        uint32_t store = 0u;
        uint32_t vf = 0u;
        uint32_t vi = 0u;
        uint32_t acc = 0u;
    };

    thread_local ActivePipelineMasks *t_activePipelineMasks = nullptr;

    inline ActivePipelineMasks *activeMasksFor(const VU1Interpreter *self)
    {
        ActivePipelineMasks *masks = t_activePipelineMasks;
        return (masks && masks->owner == self) ? masks : nullptr;
    }

    struct ActivePipelineMasksScope
    {
        ActivePipelineMasks *prev = nullptr;
        explicit ActivePipelineMasksScope(ActivePipelineMasks *next)
            : prev(t_activePipelineMasks)
        {
            t_activePipelineMasks = next;
        }
        ~ActivePipelineMasksScope()
        {
            t_activePipelineMasks = prev;
        }
    };

    struct SkipFmacFlagsScope
    {
        bool prev = false;
        SkipFmacFlagsScope() : prev(t_vu1SkipFmacFlags) { t_vu1SkipFmacFlags = false; }
        ~SkipFmacFlagsScope() { t_vu1SkipFmacFlags = prev; }
    };

    // ========================================================================
    // Phase B2.1: Per-generation static liveness/hazard side-table + VU1 dumper
    // Kept completely out of ps2_vu1.h to avoid triggering PCH rebuilds.
    // ========================================================================
    struct PairFastInfo
    {
        static constexpr uint8_t kNeedsFmacFlags = 1u << 0;
        static constexpr uint8_t kDirectUpperVf = 1u << 1;
        static constexpr uint8_t kDirectLowerVf = 1u << 2;
        static constexpr uint8_t kDirectAcc = 1u << 3;
        static constexpr uint8_t kDirectVi = 1u << 4;
        static constexpr uint8_t kUpperIsNop = 1u << 5;
        static constexpr uint8_t kLowerIsNop = 1u << 6;

        uint8_t flags = kNeedsFmacFlags;
    };

    static constexpr uint32_t kFastMaxDecodedPairs = 0x4000u / 8u;
    static constexpr size_t kProgramCacheSlots = 8u;

    struct CachedProgramEntry
    {
        uint64_t codeHash64 = 0u;
        uint32_t codeSize = 0u;
        uint32_t pairCount = 0u;
        uint64_t lruTick = 0u;
        bool valid = false;
        bool hasAnyStatusReader = false;
        bool hasAnyMacReader = false;
        std::array<uint8_t, 0x4000u> rawCode{};
        std::array<PairFastInfo, kFastMaxDecodedPairs> fastPairs{};
        std::vector<uint8_t> decodedStorage; // Raw byte storage for DecodedInstructionPair[kFastMaxDecodedPairs]
    };

    struct FastInterpreterSideState
    {
        uint64_t codeHash64 = 0u;
        uint32_t pairCount = 0u;
        uint32_t lastStartPc = 0u;
        uint64_t lruCounter = 0u;
        bool analysisValid = false;
        bool pipelinesClean = false;
        bool hasAnyStatusReader = false;
        bool hasAnyMacReader = false;
        int activeCacheSlot = -1;
        std::array<PairFastInfo, kFastMaxDecodedPairs> pairs{};
        std::array<CachedProgramEntry, kProgramCacheSlots> programCache{};
    };

    FastInterpreterSideState &fastSideStateFor(const VU1Interpreter *self)
    {
        constexpr size_t kFastSlots = 8u;
        static std::array<std::atomic<const VU1Interpreter *>, kFastSlots> s_keys{};
        static std::array<FastInterpreterSideState, kFastSlots> s_slots{};
        static std::mutex s_regMutex;
        static std::unordered_map<const VU1Interpreter *, std::unique_ptr<FastInterpreterSideState>> s_overflow;

        for (size_t i = 0; i < kFastSlots; ++i)
        {
            if (s_keys[i].load(std::memory_order_acquire) == self)
                return s_slots[i];
        }

        std::lock_guard<std::mutex> lock(s_regMutex);
        for (size_t i = 0; i < kFastSlots; ++i)
        {
            const VU1Interpreter *cur = s_keys[i].load(std::memory_order_relaxed);
            if (cur == self)
                return s_slots[i];
            if (cur == nullptr)
            {
                s_keys[i].store(self, std::memory_order_release);
                return s_slots[i];
            }
        }
        auto &ptr = s_overflow[self];
        if (!ptr)
            ptr = std::make_unique<FastInterpreterSideState>();
        return *ptr;
    }

    uint64_t fnv1aHash64(const uint8_t *data, uint32_t size)
    {
        uint64_t h = 14695981039346656037ull;
        if (!data)
            return h;
        const uint32_t words = size >> 3;
        for (uint32_t i = 0; i < words; ++i)
        {
            uint64_t w = 0u;
            std::memcpy(&w, data + (i << 3), sizeof(w));
            h ^= w;
            h *= 1099511628211ull;
        }
        for (uint32_t i = words << 3; i < size; ++i)
        {
            h ^= static_cast<uint64_t>(data[i]);
            h *= 1099511628211ull;
        }
        return h;
    }

    std::string hexHash16(uint64_t h)
    {
        char buf[17];
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
        return std::string(buf);
    }

    bool upperWritesFmacFlags(uint32_t upper)
    {
        if (DEST(upper) == 0u)
            return false;
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        if (op <= 0x0Fu)
            return true;
        if ((op >= 0x18u && op <= 0x1Cu) || op == 0x1Eu)
            return true;
        if ((op >= 0x20u && op <= 0x2Au) || (op >= 0x2Cu && op <= 0x2Eu))
            return true;
        if (op >= 0x3Cu)
        {
            const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
            return special <= 0x0Fu ||
                   (special >= 0x18u && special <= 0x1Cu) ||
                   special == 0x1Eu ||
                   (special >= 0x20u && special <= 0x2Au) ||
                   (special >= 0x2Cu && special <= 0x2Eu);
        }
        return false;
    }

    bool upperIsPartialCrossOp(uint32_t upper)
    {
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        if (op == 0x2Eu)
            return DEST(upper) != 0xEu;
        if (op >= 0x3Cu)
        {
            const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
            if (special == 0x2Eu)
                return DEST(upper) != 0xEu;
        }
        return false;
    }

    struct Vu1DumpKey
    {
        uint64_t hash = 0u;
        uint32_t startPc = 0u;
        bool operator==(const Vu1DumpKey &o) const { return hash == o.hash && startPc == o.startPc; }
    };

    struct Vu1DumpKeyHash
    {
        size_t operator()(const Vu1DumpKey &k) const
        {
            return std::hash<uint64_t>{}(k.hash ^ (static_cast<uint64_t>(k.startPc) * 0x9E3779B97F4A7C15ull));
        }
    };

    struct Vu1DumpStats
    {
        uint64_t calls = 0u;
        uint64_t totalCycles = 0u;
        uint64_t totalNs = 0u;
        uint64_t xgkickNs = 0u;
    };

    class Vu1DumpTracker
    {
    public:
        static Vu1DumpTracker &instance()
        {
            static Vu1DumpTracker s_tracker;
            return s_tracker;
        }

        void ensureDumped(uint64_t hash, uint32_t startPc, const uint8_t *vuCode, uint32_t codeSize)
        {
            if (!vuCode || codeSize == 0u)
                return;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_dumpedHashes.insert(hash).second)
                return;

            const char *envDir = std::getenv("PS2X_LOG_DIR");
            const std::filesystem::path dir = (envDir && envDir[0] != '\0')
                                                  ? std::filesystem::path(envDir)
                                                  : std::filesystem::path("logs");
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const std::filesystem::path outPath = dir / ("vu1_prog_" + hexHash16(hash) + ".bin");
            std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
            if (out)
            {
                out.write(reinterpret_cast<const char *>(vuCode), static_cast<std::streamsize>(codeSize));
                out.close();
                std::cout << "[vu1:dump] wrote " << outPath.string()
                          << " hash=" << hexHash16(hash)
                          << " size=" << codeSize
                          << " firstStartPC=0x" << std::hex << startPc << std::dec << std::endl;
            }
        }

        void record(uint64_t hash, uint32_t startPc, uint64_t cycles, uint64_t totalNs, uint64_t xgkickNs)
        {
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard<std::mutex> lock(m_mutex);
            Vu1DumpStats &st = m_stats[{hash, startPc}];
            ++st.calls;
            st.totalCycles += cycles;
            st.totalNs += totalNs;
            st.xgkickNs += xgkickNs;
            m_totalCycles += cycles;

            if (m_lastLog.time_since_epoch().count() == 0)
                m_lastLog = now;
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastLog).count() >= 5000)
            {
                m_lastLog = now;
                logTopLocked("periodic");
            }
        }

        ~Vu1DumpTracker()
        {
            if (!vu1DumpEnabled())
                return;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_stats.empty())
                logTopLocked("exit");
        }

    private:
        void logTopLocked(const char *tag) const
        {
            const auto savedFlags = std::cout.flags();
            const auto savedPrec = std::cout.precision();
            std::vector<std::pair<Vu1DumpKey, Vu1DumpStats>> rows(m_stats.begin(), m_stats.end());
            std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b)
                      { return a.second.totalCycles > b.second.totalCycles; });
            const size_t limit = std::min<size_t>(rows.size(), 10u);
            std::cout << "[vu1:dump:top:" << tag << "] unique=" << rows.size()
                      << " totalCyc=" << m_totalCycles << std::endl;
            for (size_t idx = 0; idx < limit; ++idx)
            {
                const auto &[k, st] = rows[idx];
                const double totalMs = st.totalNs / 1e6;
                const double xgMs = st.xgkickNs / 1e6;
                const double selfMs = std::max(0.0, totalMs - xgMs);
                const double pct = m_totalCycles > 0u
                                       ? (100.0 * static_cast<double>(st.totalCycles) / static_cast<double>(m_totalCycles))
                                       : 0.0;
                const double selfMhz = st.totalCycles / std::max(1.0, selfMs * 1e3);
                std::cout << "[vu1:dump:top] #" << (idx + 1)
                          << " hash=" << hexHash16(k.hash)
                          << " startPC=0x" << std::hex << k.startPc << std::dec
                          << " calls=" << st.calls
                          << " cyc=" << st.totalCycles
                          << " (" << std::fixed << std::setprecision(1) << pct << "%)"
                          << " selfMs=" << selfMs
                          << " totalMs=" << totalMs
                          << " selfMhz=" << selfMhz
                          << std::endl;
            }
            std::cout.flags(savedFlags);
            std::cout.precision(savedPrec);
        }

        std::mutex m_mutex;
        std::unordered_set<uint64_t> m_dumpedHashes;
        std::unordered_map<Vu1DumpKey, Vu1DumpStats, Vu1DumpKeyHash> m_stats;
        uint64_t m_totalCycles = 0u;
        std::chrono::steady_clock::time_point m_lastLog{};
    };
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    FastInterpreterSideState &side = fastSideStateFor(this);
    const bool fastEngine = vu1FastEngineEnabled();
    const bool canUseMonotonicEpoch =
        fastEngine &&
        m_cycle > 0u &&
        m_cycle < (1ull << 60) &&
        m_nextWriteSequence < (1ull << 60);

    if (!canUseMonotonicEpoch || !side.pipelinesClean)
    {
        for (FlagPipelineEntry &entry : m_flagPipeline)
            entry.valid = false;
        m_fdiv.valid = false;
        for (ScalarPipelineEntry &entry : m_efu)
            entry.valid = false;
        for (PendingStore &store : m_storePipeline)
            store.valid = false;
        for (PendingVfWrite &write : m_vfWritePipeline)
            write.valid = false;
        for (PendingViWrite &write : m_viWritePipeline)
            write.valid = false;
        for (PendingAccWrite &write : m_accWritePipeline)
            write.valid = false;
        resetXgkickState(m_xgkick);
        if (ActivePipelineMasks *masks = activeMasksFor(this))
        {
            masks->flag = 0u;
            masks->efu = 0u;
            masks->store = 0u;
            masks->vf = 0u;
            masks->vi = 0u;
            masks->acc = 0u;
        }
    }

    if (canUseMonotonicEpoch)
    {
        // Monotonic cycle epoch: advancing by 64 exceeds every pipeline latency
        // (max EFU = 54, VF/VI = 4), invalidating all prior ready timestamps
        // without zeroing 2.3 KB of m_*Ready / m_*LatestWrite arrays per MSCAL.
        // m_nextWriteSequence keeps increasing monotonically so no stale
        // m_*LatestWrite sequence can ever match a new write.
        m_cycle += 64u;
        m_state.cycles = m_cycle;
    }
    else
    {
        if (m_cycle >= (1ull << 60))
        {
            m_cycle = 0u;
            m_state.cycles = 0u;
        }
        m_vfReady = {};
        m_viReady = {};
        m_accReady = {};
        m_vfLatestWrite = {};
        m_viLatestWrite = {};
        m_accLatestWrite = {};
        m_nextWriteSequence = 0;
    }
    side.pipelinesClean = true;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    fastSideStateFor(this).pipelinesClean = false;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const double q = operand(m_state.q);
    const double i = operand(m_state.i);
    double exactDouble = 0.0;

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            exactDouble = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            exactDouble = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            exactDouble = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            exactDouble = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            exactDouble = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                exactDouble = vs(component) * q;
                break;
            case 0x1Eu:
                exactDouble = vs(component) * i;
                break;
            case 0x20u:
                exactDouble = vs(component) + q;
                break;
            case 0x21u:
                exactDouble = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                exactDouble = vs(component) + i;
                break;
            case 0x23u:
                exactDouble = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                exactDouble = vs(component) - q;
                break;
            case 0x25u:
                exactDouble = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                exactDouble = vs(component) - i;
                break;
            case 0x27u:
                exactDouble = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                exactDouble = vs(component) + vt(component);
                break;
            case 0x29u:
                exactDouble = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                exactDouble = vs(component) * vt(component);
                break;
            case 0x2Cu:
                exactDouble = vs(component) - vt(component);
                break;
            case 0x2Du:
                exactDouble = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                exactDouble = component == 3u
                                  ? 0.0
                                  : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        result = static_cast<long double>(exactDouble);
        return true;
    }

    if (special <= 0x03u)
        exactDouble = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        exactDouble = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        exactDouble = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        exactDouble = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        exactDouble = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            exactDouble = vs(component) * q;
            break;
        case 0x1Eu:
            exactDouble = vs(component) * i;
            break;
        case 0x20u:
            exactDouble = vs(component) + q;
            break;
        case 0x21u:
            exactDouble = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            exactDouble = vs(component) + i;
            break;
        case 0x23u:
            exactDouble = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            exactDouble = vs(component) - q;
            break;
        case 0x25u:
            exactDouble = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            exactDouble = vs(component) - i;
            break;
        case 0x27u:
            exactDouble = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            exactDouble = vs(component) + vt(component);
            break;
        case 0x29u:
            exactDouble = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            exactDouble = vs(component) * vt(component);
            break;
        case 0x2Cu:
            exactDouble = vs(component) - vt(component);
            break;
        case 0x2Du:
            exactDouble = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            exactDouble = component == 3u
                              ? 0.0
                              : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    result = static_cast<long double>(exactDouble);
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const double exactDouble = static_cast<double>(exactResult);
    const bool negative = std::signbit(exactDouble);
    const double magnitude = std::fabs(exactDouble);
    constexpr double maximum = static_cast<double>(std::numeric_limits<float>::max());
    constexpr double minimum = static_cast<double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = normalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = normalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = normalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = normalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = normalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        const double exactProduct = static_cast<double>(left) * static_cast<double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, static_cast<long double>(exactProduct));
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    FlagPipelineEntry *entry = nullptr;
    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t freeMask = (~masks->flag) & ((1u << kMaxFlagEntries) - 1u);
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->flag |= (1u << idx);
            entry = &m_flagPipeline[idx];
        }
    }
    else
    {
        for (FlagPipelineEntry &candidate : m_flagPipeline)
        {
            if (!candidate.valid)
            {
                entry = &candidate;
                break;
            }
        }
    }
    if (!entry)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }

    entry->valid = true;
    entry->issueCycle = m_cycle;
    entry->readyCycle = m_cycle + kFmacLatency;
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->clip = 0u;
    entry->writesMac = true;
    entry->writesStatus = true;
    entry->writesSticky = false;
    entry->writesClip = false;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    ActivePipelineMasks *masks = activeMasksFor(this);
    if (masks)
    {
        uint32_t active = masks->flag;
        while (active != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(active));
            active &= active - 1u;
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            if (entry.issueCycle == m_cycle)
                entry.writesStatus = false;
        }
        const uint32_t freeMask = (~masks->flag) & ((1u << kMaxFlagEntries) - 1u);
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->flag |= (1u << idx);
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.mac = 0u;
            entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
            entry.extraSticky = 0u;
            entry.clip = 0u;
            entry.writesMac = false;
            entry.writesStatus = false;
            entry.writesSticky = true;
            entry.writesClip = false;
            return;
        }
        reportReservedInstruction(false, 0xFFFFFFFEu);
        return;
    }

    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
            entry.writesSticky = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t freeMask = (~masks->flag) & ((1u << kMaxFlagEntries) - 1u);
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->flag |= (1u << idx);
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.mac = 0u;
            entry.status = 0u;
            entry.extraSticky = 0u;
            entry.clip = m_workingClip;
            entry.writesMac = false;
            entry.writesStatus = false;
            entry.writesSticky = false;
            entry.writesClip = true;
            return;
        }
        reportReservedInstruction(true, 0xFFFFFFFDu);
        return;
    }

    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t anyMask = masks->flag | masks->efu | masks->store |
                                 masks->vf | masks->vi | masks->acc;
        if ((anyMask | static_cast<uint32_t>(m_fdiv.valid)) == 0u) [[likely]]
            return;

        uint32_t active = masks->flag;
        while (active != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(active));
            active &= active - 1u;
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            if (entry.issueCycle == m_cycle)
                entry.writesClip = false;
        }
        const uint32_t freeMask = (~masks->flag) & ((1u << kMaxFlagEntries) - 1u);
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->flag |= (1u << idx);
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.mac = 0u;
            entry.status = 0u;
            entry.extraSticky = 0u;
            entry.clip = m_workingClip;
            entry.writesMac = false;
            entry.writesStatus = false;
            entry.writesSticky = false;
            entry.writesClip = true;
            return;
        }
        reportReservedInstruction(false, 0xFFFFFFFAu);
        return;
    }

    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = m_cycle;
            entry.readyCycle = m_cycle + kFmacLatency;
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t freeMask = (~masks->efu) & 0x3u;
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->efu |= (1u << idx);
            ScalarPipelineEntry &entry = m_efu[idx];
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            entry.value = value;
            entry.statusDi = 0u;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
        reportReservedInstruction(false, 0xFFFFFFF9u);
        return;
    }

    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    PendingStore *slot = nullptr;
    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t freeMask = (~masks->store) & ((1u << kMaxPendingStores) - 1u);
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->store |= (1u << idx);
            slot = &m_storePipeline[idx];
        }
    }
    else
    {
        for (PendingStore &store : m_storePipeline)
        {
            if (!store.valid)
            {
                slot = &store;
                break;
            }
        }
    }
    if (!slot)
    {
        reportReservedInstruction(false, 0xFFFFFFFCu);
        return;
    }
    slot->valid = true;
    slot->readyCycle = m_cycle + 1u;
    slot->address = address;
    slot->laneMask = laneMask;
    std::memcpy(slot->words.data(), words, 16u);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    PendingVfWrite *slot = nullptr;
    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t freeMask = (~masks->vf) & ((1u << kMaxPendingVfWrites) - 1u);
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->vf |= (1u << idx);
            slot = &m_vfWritePipeline[idx];
        }
    }
    else
    {
        for (PendingVfWrite &write : m_vfWritePipeline)
        {
            if (!write.valid)
            {
                slot = &write;
                break;
            }
        }
    }
    if (!slot)
    {
        reportReservedInstruction(false, 0xFFFFFFF7u);
        return;
    }
    slot->valid = true;
    slot->readyCycle = m_cycle + latency;
    slot->sequence = ++m_nextWriteSequence;
    slot->reg = reg;
    slot->laneMask = laneMask;
    std::memcpy(slot->value.data(), value, 16u);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((laneMask & laneForComponent(component)) != 0u)
            m_vfLatestWrite[reg][component] = slot->sequence;
    }
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    PendingViWrite *slot = nullptr;
    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t freeMask = (~masks->vi) & ((1u << kMaxPendingViWrites) - 1u);
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->vi |= (1u << idx);
            slot = &m_viWritePipeline[idx];
        }
    }
    else
    {
        for (PendingViWrite &write : m_viWritePipeline)
        {
            if (!write.valid)
            {
                slot = &write;
                break;
            }
        }
    }
    if (!slot)
    {
        reportReservedInstruction(false, 0xFFFFFFF6u);
        return;
    }
    slot->valid = true;
    slot->readyCycle = m_cycle + latency;
    slot->sequence = ++m_nextWriteSequence;
    slot->reg = reg;
    slot->value = value;
    m_viLatestWrite[reg] = slot->sequence;
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    PendingAccWrite *slot = nullptr;
    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t freeMask = (~masks->acc) & ((1u << kMaxPendingAccWrites) - 1u);
        if (freeMask != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
            masks->acc |= (1u << idx);
            slot = &m_accWritePipeline[idx];
        }
    }
    else
    {
        for (PendingAccWrite &write : m_accWritePipeline)
        {
            if (!write.valid)
            {
                slot = &write;
                break;
            }
        }
    }
    if (!slot)
    {
        reportReservedInstruction(true, 0xFFFFFFF5u);
        return;
    }
    slot->valid = true;
    slot->readyCycle = m_cycle + latency;
    slot->sequence = ++m_nextWriteSequence;
    slot->laneMask = laneMask;
    std::memcpy(slot->value.data(), value, 16u);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((laneMask & laneForComponent(component)) != 0u)
            m_accLatestWrite[component] = slot->sequence;
    }
}

void VU1Interpreter::commitReadyPipelines()
{
    const auto commitFlagEntry = [this](FlagPipelineEntry &entry)
    {
        if (entry.writesMac)
            m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
        {
            m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        }
        if (entry.writesClip)
            m_state.clip = entry.clip;
        entry.valid = false;
    };

    const auto commitStoreEntry = [this](PendingStore &store)
    {
        if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
        {
            if (store.laneMask == 0xFu)
            {
                std::memcpy(m_activeVuData + store.address, store.words.data(), 16u);
            }
            else
            {
                uint32_t oldWords[4]{};
                std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((store.laneMask & laneForComponent(component)) != 0u)
                        oldWords[component] = store.words[component];
                }
                std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
            }
        }
        store.valid = false;
    };

    const auto commitVfEntry = [this](PendingVfWrite &write)
    {
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_vfLatestWrite[write.reg][component] == write.sequence)
            {
                m_state.vf[write.reg][component] = write.value[component];
            }
        }
        write.valid = false;
    };

    const auto commitViEntry = [this](PendingViWrite &write)
    {
        if (m_viLatestWrite[write.reg] == write.sequence)
            m_state.vi[write.reg] = static_cast<int16_t>(write.value);
        write.valid = false;
    };

    const auto commitAccEntry = [this](PendingAccWrite &write)
    {
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_accLatestWrite[component] == write.sequence)
            {
                m_state.acc[component] = write.value[component];
            }
        }
        write.valid = false;
    };

    if (ActivePipelineMasks *masks = activeMasksFor(this))
    {
        const uint32_t anyMask = masks->flag | masks->efu | masks->store |
                                 masks->vf | masks->vi | masks->acc;
        if ((anyMask | static_cast<uint32_t>(m_fdiv.valid)) == 0u) [[likely]]
            return;

        uint32_t active = masks->flag;
        while (active != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(active));
            active &= active - 1u;
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            if (entry.readyCycle > m_cycle)
                continue;
            commitFlagEntry(entry);
            masks->flag &= ~(1u << idx);
        }

        if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
        {
            m_state.q = m_fdiv.value;
            const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
            m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            m_fdiv.valid = false;
        }

        active = masks->efu;
        while (active != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(active));
            active &= active - 1u;
            ScalarPipelineEntry &entry = m_efu[idx];
            if (entry.readyCycle > m_cycle)
                continue;
            m_state.p = entry.value;
            entry.valid = false;
            masks->efu &= ~(1u << idx);
        }

        active = masks->store;
        while (active != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(active));
            active &= active - 1u;
            PendingStore &store = m_storePipeline[idx];
            if (store.readyCycle > m_cycle)
                continue;
            commitStoreEntry(store);
            masks->store &= ~(1u << idx);
        }

        active = masks->vf;
        while (active != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(active));
            active &= active - 1u;
            PendingVfWrite &write = m_vfWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            commitVfEntry(write);
            masks->vf &= ~(1u << idx);
        }

        active = masks->vi;
        while (active != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(active));
            active &= active - 1u;
            PendingViWrite &write = m_viWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            commitViEntry(write);
            masks->vi &= ~(1u << idx);
        }

        active = masks->acc;
        while (active != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(active));
            active &= active - 1u;
            PendingAccWrite &write = m_accWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            commitAccEntry(write);
            masks->acc &= ~(1u << idx);
        }
        return;
    }

    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid || entry.readyCycle > m_cycle)
            continue;
        commitFlagEntry(entry);
    }

    if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
    {
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv.valid = false;
    }

    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (entry.valid && entry.readyCycle <= m_cycle)
        {
            m_state.p = entry.value;
            entry.valid = false;
        }
    }

    for (PendingStore &store : m_storePipeline)
    {
        if (!store.valid || store.readyCycle > m_cycle)
            continue;
        commitStoreEntry(store);
    }

    for (PendingVfWrite &write : m_vfWritePipeline)
    {
        if (!write.valid || write.readyCycle > m_cycle)
            continue;
        commitVfEntry(write);
    }

    for (PendingViWrite &write : m_viWritePipeline)
    {
        if (!write.valid || write.readyCycle > m_cycle)
            continue;
        commitViEntry(write);
    }

    for (PendingAccWrite &write : m_accWritePipeline)
    {
        if (!write.valid || write.readyCycle > m_cycle)
            continue;
        commitAccEntry(write);
    }
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    const uint32_t dataSize = m_activeVuDataSize;
    const bool isPow2Size = (dataSize & (dataSize - 1u)) == 0u;
    const uint32_t dataMask = dataSize - 1u;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t rawSrc = m_xgkick.sourceAddress + qwordOffset;
        const uint32_t src = isPow2Size ? (rawSrc & dataMask) : (rawSrc % dataSize);
        if (src + 16u <= dataSize) [[likely]]
        {
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + src, 16u);
        }
        else if (dataSize >= 16u)
        {
            const uint32_t firstPart = dataSize - src;
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + src, firstPart);
            std::memcpy(m_xgkick.packet.data() + qwordOffset + firstPart, m_activeVuData, 16u - firstPart);
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t source = (rawSrc + i) % dataSize;
                m_xgkick.packet[qwordOffset + i] = m_activeVuData[source];
            }
        }
        m_xgkick.copiedBytes = qwordOffset + 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

static uint64_t g_vuProfXgkickNs = 0u;
static thread_local std::vector<std::vector<uint8_t>> *t_verifyInterpPackets = nullptr;

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;
    if (t_verifyInterpPackets != nullptr) [[unlikely]]
    {
        t_verifyInterpPackets->emplace_back(
            m_xgkick.packet.data(),
            m_xgkick.packet.data() + m_xgkick.totalBytes);
    }
    static const bool s_xgProf = []() {
        const char *e = std::getenv("PS2X_PROFILE");
        return (e && e[0] == '1') || vu1DumpEnabled();
    }();
    const auto xt0 = s_xgProf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    if (s_xgProf)
        g_vuProfXgkickNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - xt0).count());
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t dataSize = m_activeVuDataSize;
    const uint32_t rawAddress = qwordAddress * 16u;
    const uint32_t sourceAddress = (dataSize & (dataSize - 1u)) == 0u
                                       ? (rawAddress & (dataSize - 1u))
                                       : (rawAddress % dataSize);
    resetXgkickState(m_xgkick);
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    commitReadyPipelines();
    progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
    {
        if (m_xgkick.active || m_cycle + 1u == targetCycle)
        {
            advanceOneCycle();
            continue;
        }

        uint64_t nextEvent = targetCycle;
        if (m_fdiv.valid && m_fdiv.readyCycle < nextEvent)
            nextEvent = m_fdiv.readyCycle;

        if (const ActivePipelineMasks *masks = activeMasksFor(this))
        {
            auto scanMask = [&nextEvent](uint32_t m, const auto &arr)
            {
                while (m != 0u)
                {
                    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
                    m &= m - 1u;
                    if (arr[idx].readyCycle < nextEvent)
                        nextEvent = arr[idx].readyCycle;
                }
            };
            scanMask(masks->flag, m_flagPipeline);
            scanMask(masks->efu, m_efu);
            scanMask(masks->store, m_storePipeline);
            scanMask(masks->vf, m_vfWritePipeline);
            scanMask(masks->vi, m_viWritePipeline);
            scanMask(masks->acc, m_accWritePipeline);
        }
        else
        {
            for (const FlagPipelineEntry &e : m_flagPipeline)
                if (e.valid && e.readyCycle < nextEvent)
                    nextEvent = e.readyCycle;
            for (const ScalarPipelineEntry &e : m_efu)
                if (e.valid && e.readyCycle < nextEvent)
                    nextEvent = e.readyCycle;
            for (const PendingStore &e : m_storePipeline)
                if (e.valid && e.readyCycle < nextEvent)
                    nextEvent = e.readyCycle;
            for (const PendingVfWrite &e : m_vfWritePipeline)
                if (e.valid && e.readyCycle < nextEvent)
                    nextEvent = e.readyCycle;
            for (const PendingViWrite &e : m_viWritePipeline)
                if (e.valid && e.readyCycle < nextEvent)
                    nextEvent = e.readyCycle;
            for (const PendingAccWrite &e : m_accWritePipeline)
                if (e.valid && e.readyCycle < nextEvent)
                    nextEvent = e.readyCycle;
        }

        if (nextEvent <= m_cycle)
            nextEvent = m_cycle + 1u;
        m_cycle = nextEvent;
        m_state.cycles = m_cycle;
        commitReadyPipelines();
    }
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active)
        return true;
    if (const ActivePipelineMasks *masks = activeMasksFor(this))
    {
        return (masks->flag | masks->efu | masks->store |
                masks->vf | masks->vi | masks->acc) != 0u;
    }
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            return true;
    for (const FlagPipelineEntry &entry : m_flagPipeline)
        if (entry.valid)
            return true;
    for (const PendingStore &store : m_storePipeline)
        if (store.valid)
            return true;
    for (const PendingVfWrite &write : m_vfWritePipeline)
        if (write.valid)
            return true;
    for (const PendingViWrite &write : m_viWritePipeline)
        if (write.valid)
            return true;
    for (const PendingAccWrite &write : m_accWritePipeline)
        if (write.valid)
            return true;
    return false;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
        advanceOneCycle();
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    auto checkVfReads = [&](const InstructionUsage &usage)
    {
        for (uint32_t index = 0; index < usage.vfReadCount; ++index)
        {
            const VfAccess &access = usage.vfRead[index];
            const uint64_t *r = m_vfReady[access.reg].data();
            const uint8_t lanes = access.lanes;
            if (lanes == 0xFu) [[likely]]
            {
                const uint64_t m01 = r[0] > r[1] ? r[0] : r[1];
                const uint64_t m23 = r[2] > r[3] ? r[2] : r[3];
                const uint64_t m = m01 > m23 ? m01 : m23;
                if (m > ready)
                    ready = m;
            }
            else
            {
                if ((lanes & 0x8u) != 0u && r[0] > ready) ready = r[0];
                if ((lanes & 0x4u) != 0u && r[1] > ready) ready = r[1];
                if ((lanes & 0x2u) != 0u && r[2] > ready) ready = r[2];
                if ((lanes & 0x1u) != 0u && r[3] > ready) ready = r[3];
            }
        }
    };

    checkVfReads(decoded.upperUsage);
    if (decoded.upperUsage.accRead != 0u)
    {
        const uint8_t lanes = decoded.upperUsage.accRead;
        if ((lanes & 0x8u) != 0u && m_accReady[0] > ready) ready = m_accReady[0];
        if ((lanes & 0x4u) != 0u && m_accReady[1] > ready) ready = m_accReady[1];
        if ((lanes & 0x2u) != 0u && m_accReady[2] > ready) ready = m_accReady[2];
        if ((lanes & 0x1u) != 0u && m_accReady[3] > ready) ready = m_accReady[3];
    }

    if (decoded.lowerUsage.vfReadCount != 0u)
        checkVfReads(decoded.lowerUsage);

    uint32_t viReadMask = decoded.lowerUsage.viRead & 0xFFFEu;
    while (viReadMask != 0u)
    {
        const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viReadMask));
        viReadMask &= viReadMask - 1u;
        if (m_viReady[reg] > ready)
            ready = m_viReady[reg];
    }

    const uint8_t lowerPipe = decoded.lowerUsage.pipeline;
    if (lowerPipe == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    else if (lowerPipe == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    else if (lowerPipe == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);

    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        const uint64_t readyCycle = m_cycle + latency;
        uint64_t *r = m_vfReady[lowerWrite.reg].data();
        const uint8_t lanes = lowerWrite.lanes;
        if (lanes == 0xFu) [[likely]]
        {
            r[0] = readyCycle;
            r[1] = readyCycle;
            r[2] = readyCycle;
            r[3] = readyCycle;
        }
        else
        {
            if (lanes & 0x8u) r[0] = readyCycle;
            if (lanes & 0x4u) r[1] = readyCycle;
            if (lanes & 0x2u) r[2] = readyCycle;
            if (lanes & 0x1u) r[3] = readyCycle;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        const uint64_t readyCycle = m_cycle + latency;
        uint64_t *r = m_vfReady[upperWrite.reg].data();
        const uint8_t lanes = upperWrite.lanes;
        if (lanes == 0xFu) [[likely]]
        {
            r[0] = readyCycle;
            r[1] = readyCycle;
            r[2] = readyCycle;
            r[3] = readyCycle;
        }
        else
        {
            if (lanes & 0x8u) r[0] = readyCycle;
            if (lanes & 0x4u) r[1] = readyCycle;
            if (lanes & 0x2u) r[2] = readyCycle;
            if (lanes & 0x1u) r[3] = readyCycle;
        }
    }

    uint32_t viWriteMask = decoded.lowerUsage.viWrite & 0xFFFEu;
    if (viWriteMask != 0u)
    {
        const uint64_t viReadyCycle = m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
        while (viWriteMask != 0u)
        {
            const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viWriteMask));
            viWriteMask &= viWriteMask - 1u;
            m_viReady[reg] = viReadyCycle;
        }
    }
    if (decoded.upperUsage.accWrite != 0u)
    {
        const uint64_t accReadyCycle = m_cycle + kAccForwardLatency;
        const uint8_t lanes = decoded.upperUsage.accWrite;
        if (lanes == 0xFu) [[likely]]
        {
            m_accReady[0] = accReadyCycle;
            m_accReady[1] = accReadyCycle;
            m_accReady[2] = accReadyCycle;
            m_accReady[3] = accReadyCycle;
        }
        else
        {
            if (lanes & 0x8u) m_accReady[0] = accReadyCycle;
            if (lanes & 0x4u) m_accReady[1] = accReadyCycle;
            if (lanes & 0x2u) m_accReady[2] = accReadyCycle;
            if (lanes & 0x1u) m_accReady[3] = accReadyCycle;
        }
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x77:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7C:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x79:
            usage.latency = 29u;
            break;
        case 0x7D:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    static_assert(kFastMaxDecodedPairs == kMaxDecodedPairs, "Fast side-table size must match kMaxDecodedPairs");
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    FastInterpreterSideState &side = fastSideStateFor(this);
    const uint64_t codeHash = fnv1aHash64(vuCode, codeSize);

    // Phase B2.1: Hash-keyed 8-entry LRU cache so repeated VIF1 MPG uploads of
    // the same microprograms skip 2048-pair re-decoding and CFG/liveness rebuilds.
    if (vu1FastEngineEnabled() && codeSize <= 0x4000u && pairCount > 0u)
    {
        for (size_t slot = 0; slot < kProgramCacheSlots; ++slot)
        {
            CachedProgramEntry &entry = side.programCache[slot];
            if (entry.valid &&
                entry.codeHash64 == codeHash &&
                entry.codeSize == codeSize &&
                entry.pairCount == pairCount &&
                std::memcmp(entry.rawCode.data(), vuCode, codeSize) == 0)
            {
                entry.lruTick = ++side.lruCounter;
                side.codeHash64 = codeHash;
                side.pairCount = pairCount;
                side.hasAnyStatusReader = entry.hasAnyStatusReader;
                side.hasAnyMacReader = entry.hasAnyMacReader;
                side.activeCacheSlot = static_cast<int>(slot);
                side.analysisValid = true;
                m_cachedVuCode = vuCode;
                m_cachedMemory = memory;
                m_cachedCodeSize = codeSize;
                m_cachedCodeGeneration = generation;
                m_decodedCodeCacheValid = true;
                return;
            }
        }
    }

    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;

    // Phase B2.1: Static liveness + 4-cycle WAW hazard analysis per generation
    side.codeHash64 = codeHash;
    side.pairCount = pairCount;
    side.activeCacheSlot = -1;
    side.analysisValid = false;
    side.hasAnyStatusReader = false;
    side.hasAnyMacReader = false;

    if (pairCount == 0u)
        return;

    // Default every pair to conservative slow-path flags.
    for (uint32_t i = 0; i < pairCount; ++i)
    {
        uint8_t flags = PairFastInfo::kNeedsFmacFlags;
        if (isUpperNop(m_decodedCodeCache[i].upper))
            flags |= PairFastInfo::kUpperIsNop;
        if (m_decodedCodeCache[i].lower == 0u || m_decodedCodeCache[i].lower == 0x8000033Cu)
            flags |= PairFastInfo::kLowerIsNop;
        side.pairs[i].flags = flags;
    }

    // Keep VU0 on 100% conservative slow path (EE COP2 reads VU0 MAC/STATUS/VF on exit).
    if (m_unit != Unit::VU1)
    {
        side.analysisValid = true;
        return;
    }

    const uint32_t pairMask = microAddressMask() >> 3;
    std::array<uint8_t, kMaxDecodedPairs> isBranch{};
    std::array<uint8_t, kMaxDecodedPairs> isIndirectBranch{};
    std::array<uint8_t, kMaxDecodedPairs> isUncondStaticBranch{};
    std::array<uint8_t, kMaxDecodedPairs> isCondStaticBranch{};
    std::array<uint16_t, kMaxDecodedPairs> branchTarget{};
    std::array<uint8_t, kMaxDecodedPairs> isDelaySlot{};
    std::array<uint8_t, kMaxDecodedPairs> isBranchTarget{};
    std::array<uint8_t, kMaxDecodedPairs> isXgkick{};
    std::array<uint8_t, kMaxDecodedPairs> isHaltBit{};
    std::array<uint8_t, kMaxDecodedPairs> isHaltDelaySlot{};
    std::array<uint8_t, kMaxDecodedPairs> isPartialCross{};
    std::array<uint8_t, kMaxDecodedPairs> readsMac{};
    std::array<uint8_t, kMaxDecodedPairs> readsStatus{};
    std::array<uint8_t, kMaxDecodedPairs> writesMac{};

    for (uint32_t i = 0; i < pairCount; ++i)
    {
        const DecodedInstructionPair &d = m_decodedCodeCache[i];
        const uint32_t next = (i + 1u < pairCount) ? (i + 1u) : 0u;
        writesMac[i] = upperWritesFmacFlags(d.upper) ? 1u : 0u;
        isPartialCross[i] = upperIsPartialCrossOp(d.upper) ? 1u : 0u;
        if (d.eBit || d.dBit || d.tBit)
            isHaltBit[i] = 1u;
        if (d.eBit)
            isHaltDelaySlot[next] = 1u;

        if (!d.iBit)
        {
            const uint8_t opHi = static_cast<uint8_t>((d.lower >> 25) & 0x7Fu);
            if (opHi == 0x14u || opHi == 0x16u || opHi == 0x17u)
            {
                readsStatus[i] = 1u;
                side.hasAnyStatusReader = true;
            }
            else if (opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu)
            {
                readsMac[i] = 1u;
                side.hasAnyMacReader = true;
            }

            if (d.lowerUsage.pipeline == PipelineXgkick)
                isXgkick[i] = 1u;

            if (opHi == 0x20u || opHi == 0x21u)
            {
                const uint32_t target = static_cast<uint32_t>(static_cast<int32_t>(i + 1u) + static_cast<int32_t>(IMM11(d.lower))) & pairMask;
                isBranch[i] = 1u;
                isUncondStaticBranch[i] = 1u;
                isDelaySlot[next] = 1u;
                if (target < pairCount)
                {
                    branchTarget[i] = static_cast<uint16_t>(target);
                    isBranchTarget[target] = 1u;
                }
            }
            else if (opHi == 0x24u || opHi == 0x25u)
            {
                isBranch[i] = 1u;
                isIndirectBranch[i] = 1u;
                isDelaySlot[next] = 1u;
            }
            else if (opHi == 0x28u || opHi == 0x29u || (opHi >= 0x2Cu && opHi <= 0x2Fu))
            {
                const uint32_t target = static_cast<uint32_t>(static_cast<int32_t>(i + 1u) + static_cast<int32_t>(IMM11(d.lower))) & pairMask;
                isBranch[i] = 1u;
                isCondStaticBranch[i] = 1u;
                isDelaySlot[next] = 1u;
                if (target < pairCount)
                {
                    branchTarget[i] = static_cast<uint16_t>(target);
                    isBranchTarget[target] = 1u;
                }
            }
            if ((d.dBit || d.tBit) && isBranch[i])
                isHaltDelaySlot[next] = 1u;
        }
    }

    // Build delay-slot-aware static CFG (at most 2 static successors per pair).
    std::array<uint8_t, kMaxDecodedPairs> succCount{};
    std::array<std::array<uint16_t, 2>, kMaxDecodedPairs> succ{};
    std::array<uint8_t, kMaxDecodedPairs> unknownSucc{};

    auto addSucc = [&](uint32_t u, uint32_t v)
    {
        if (v >= pairCount)
        {
            unknownSucc[u] = 1u;
            return;
        }
        uint8_t &cnt = succCount[u];
        for (uint8_t k = 0; k < cnt; ++k)
        {
            if (succ[u][k] == v)
                return;
        }
        if (cnt < 2u)
            succ[u][cnt++] = static_cast<uint16_t>(v);
        else
            unknownSucc[u] = 1u;
    };

    for (uint32_t u = 0; u < pairCount; ++u)
    {
        const uint32_t next = (u + 1u < pairCount) ? (u + 1u) : 0u;
        const uint32_t prev = (u > 0u) ? (u - 1u) : (pairCount - 1u);

        if (isBranch[prev])
        {
            if (isBranch[u])
            {
                // Nested branch in delay slot (e.g., IBNE + BAL): handle conservatively.
                unknownSucc[u] = 1u;
                if (!isIndirectBranch[prev] && branchTarget[prev] < pairCount)
                    unknownSucc[branchTarget[prev]] = 1u;
            }
            if (isIndirectBranch[prev])
            {
                unknownSucc[u] = 1u;
                if (isBranchTarget[u])
                    addSucc(u, next);
            }
            else if (isUncondStaticBranch[prev])
            {
                addSucc(u, branchTarget[prev]);
                if (isBranchTarget[u])
                    addSucc(u, next);
            }
            else if (isCondStaticBranch[prev])
            {
                addSucc(u, branchTarget[prev]);
                addSucc(u, next);
            }
        }
        else if (m_decodedCodeCache[prev].eBit && !isBranchTarget[u])
        {
            // E-bit delay slot halts cleanly after executing u.
        }
        else
        {
            addSucc(u, next);
        }
    }

    // 1. Dead-flag liveness (MAC + sticky STATUS). CLIP/FC* is NEVER elided.
    std::array<uint8_t, kMaxDecodedPairs> statusLiveIn{};
    std::array<uint8_t, kMaxDecodedPairs> statusLiveOut{};
    if (side.hasAnyStatusReader)
    {
        for (uint32_t u = 0; u < pairCount; ++u)
        {
            if (readsStatus[u])
                statusLiveIn[u] = 1u;
            if (unknownSucc[u])
            {
                statusLiveOut[u] = 1u;
                statusLiveIn[u] = 1u;
            }
        }
        bool changed = true;
        while (changed)
        {
            changed = false;
            for (int32_t u = static_cast<int32_t>(pairCount) - 1; u >= 0; --u)
            {
                uint8_t out = statusLiveOut[u];
                for (uint8_t k = 0; k < succCount[u]; ++k)
                    out |= statusLiveIn[succ[u][k]];
                if (out != statusLiveOut[u])
                {
                    statusLiveOut[u] = out;
                    changed = true;
                }
                const uint8_t in = static_cast<uint8_t>(readsStatus[u] | out);
                if (in != statusLiveIn[u])
                {
                    statusLiveIn[u] = in;
                    changed = true;
                }
            }
        }
    }

    std::array<uint8_t, kMaxDecodedPairs> macLiveIn{};
    std::array<uint8_t, kMaxDecodedPairs> macLiveOut{};
    if (side.hasAnyMacReader)
    {
        // Step 1: min distance (in pairs) to any MAC reader (capped at 4).
        // A writesMac at u truly kills earlier MAC writers iff every MAC reader
        // reachable from u is at distance >= 4 pairs (succ minDist >= 3).
        std::array<uint8_t, kMaxDecodedPairs> minDist{};
        minDist.fill(4u);
        for (uint32_t u = 0; u < pairCount; ++u)
        {
            if (readsMac[u] || unknownSucc[u])
                minDist[u] = 0u;
        }
        for (uint32_t iter = 0; iter < 4u; ++iter)
        {
            for (int32_t u = static_cast<int32_t>(pairCount) - 1; u >= 0; --u)
            {
                uint8_t best = minDist[u];
                for (uint8_t k = 0; k < succCount[u]; ++k)
                {
                    const uint8_t cand = static_cast<uint8_t>(std::min<uint32_t>(4u, static_cast<uint32_t>(minDist[succ[u][k]]) + 1u));
                    if (cand < best)
                        best = cand;
                }
                minDist[u] = best;
            }
        }

        std::array<uint8_t, kMaxDecodedPairs> isTrueMacKill{};
        for (uint32_t u = 0; u < pairCount; ++u)
        {
            if (!writesMac[u] || readsMac[u] || unknownSucc[u])
                continue;
            bool kills = true;
            for (uint8_t k = 0; k < succCount[u]; ++k)
            {
                if (minDist[succ[u][k]] < 3u)
                {
                    kills = false;
                    break;
                }
            }
            if (kills)
                isTrueMacKill[u] = 1u;
        }

        for (uint32_t u = 0; u < pairCount; ++u)
        {
            if (readsMac[u])
                macLiveIn[u] = 1u;
            if (unknownSucc[u])
            {
                macLiveOut[u] = 1u;
                macLiveIn[u] = 1u;
            }
        }
        bool changed = true;
        while (changed)
        {
            changed = false;
            for (int32_t u = static_cast<int32_t>(pairCount) - 1; u >= 0; --u)
            {
                uint8_t out = macLiveOut[u];
                for (uint8_t k = 0; k < succCount[u]; ++k)
                    out |= macLiveIn[succ[u][k]];
                if (out != macLiveOut[u])
                {
                    macLiveOut[u] = out;
                    changed = true;
                }
                const uint8_t in = static_cast<uint8_t>(readsMac[u] | (out & (isTrueMacKill[u] ? 0u : 1u)));
                if (in != macLiveIn[u])
                {
                    macLiveIn[u] = in;
                    changed = true;
                }
            }
        }
    }

    // 2. Conservative 4-step forward WAW & hazard check for direct VF commit.
    auto canDirectCommitVf = [&](uint32_t startPair, uint8_t reg) -> bool
    {
        if (reg == 0u)
            return false;
        if (isDelaySlot[startPair] || isXgkick[startPair] ||
            isHaltBit[startPair] || isHaltDelaySlot[startPair] || unknownSucc[startPair] ||
            m_decodedCodeCache[startPair].upperVfShadowReg != 0u)
        {
            return false;
        }
        // Bounded BFS/stack up to depth 4 (max 2^4 = 16 paths).
        uint16_t curNodes[16];
        uint16_t nextNodes[16];
        uint32_t curCount = 0u;
        for (uint8_t k = 0; k < succCount[startPair]; ++k)
            curNodes[curCount++] = succ[startPair][k];

        for (uint32_t depth = 1u; depth <= 4u && curCount > 0u; ++depth)
        {
            uint32_t nextCount = 0u;
            for (uint32_t n = 0; n < curCount; ++n)
            {
                const uint32_t v = curNodes[n];
                if (unknownSucc[v] || isXgkick[v] || isHaltBit[v] || isHaltDelaySlot[v] || isPartialCross[v])
                    return false;
                const DecodedInstructionPair &dv = m_decodedCodeCache[v];
                if (dv.upperUsage.vfWrite.reg == reg || dv.upperVfShadowReg == reg)
                    return false;
                if (dv.lowerUsage.vfWrite.reg == reg && dv.suppressedLowerVf != reg)
                    return false;
                if (depth < 4u)
                {
                    for (uint8_t k = 0; k < succCount[v]; ++k)
                    {
                        const uint16_t s = succ[v][k];
                        bool dup = false;
                        for (uint32_t j = 0; j < nextCount; ++j)
                        {
                            if (nextNodes[j] == s)
                            {
                                dup = true;
                                break;
                            }
                        }
                        if (!dup)
                        {
                            if (nextCount >= 16u)
                                return false;
                            nextNodes[nextCount++] = s;
                        }
                    }
                }
            }
            std::memcpy(curNodes, nextNodes, nextCount * sizeof(uint16_t));
            curCount = nextCount;
        }
        return true;
    };

    uint32_t fmacWritersTotal = 0u;
    uint32_t fmacDeadFlags = 0u;
    uint32_t vfWritesTotal = 0u;
    uint32_t vfDirectCount = 0u;

    for (uint32_t i = 0; i < pairCount; ++i)
    {
        const DecodedInstructionPair &d = m_decodedCodeCache[i];
        uint8_t flags = side.pairs[i].flags & (PairFastInfo::kUpperIsNop | PairFastInfo::kLowerIsNop);

        const bool needFlags = (statusLiveOut[i] != 0u) || (macLiveOut[i] != 0u);
        if (needFlags)
            flags |= PairFastInfo::kNeedsFmacFlags;
        if (writesMac[i])
        {
            ++fmacWritersTotal;
            if (!needFlags)
                ++fmacDeadFlags;
        }

        const uint8_t upperReg = d.upperUsage.vfWrite.reg;
        if (upperReg != 0u)
        {
            ++vfWritesTotal;
            if (canDirectCommitVf(i, upperReg))
            {
                flags |= PairFastInfo::kDirectUpperVf;
                ++vfDirectCount;
            }
        }
        const uint8_t lowerReg = d.lowerUsage.vfWrite.reg;
        if (lowerReg != 0u && d.suppressedLowerVf != lowerReg && (!upperReg || lowerReg != upperReg))
        {
            ++vfWritesTotal;
            if (canDirectCommitVf(i, lowerReg))
            {
                flags |= PairFastInfo::kDirectLowerVf;
                ++vfDirectCount;
            }
        }
        if (d.upperUsage.accWrite != 0u && !isHaltBit[i])
            flags |= PairFastInfo::kDirectAcc;

        const uint32_t viWriteMask = d.lowerUsage.viWrite & 0xFFFEu;
        if (viWriteMask != 0u && !isHaltBit[i])
        {
            const uint32_t viLat = d.lowerUsage.viLatency != 0u ? d.lowerUsage.viLatency : d.lowerUsage.latency;
            if (viLat == 1u)
                flags |= PairFastInfo::kDirectVi;
        }
        side.pairs[i].flags = flags;
    }

    side.analysisValid = true;

    // Populate the hash-keyed LRU cache slot for instant reuse on future MPG uploads.
    if (codeSize <= 0x4000u && pairCount > 0u)
    {
        size_t victim = 0u;
        uint64_t oldestTick = UINT64_MAX;
        for (size_t slot = 0; slot < kProgramCacheSlots; ++slot)
        {
            if (!side.programCache[slot].valid)
            {
                victim = slot;
                break;
            }
            if (side.programCache[slot].lruTick < oldestTick)
            {
                oldestTick = side.programCache[slot].lruTick;
                victim = slot;
            }
        }
        CachedProgramEntry &entry = side.programCache[victim];
        entry.codeHash64 = side.codeHash64;
        entry.codeSize = codeSize;
        entry.pairCount = pairCount;
        entry.lruTick = ++side.lruCounter;
        entry.hasAnyStatusReader = side.hasAnyStatusReader;
        entry.hasAnyMacReader = side.hasAnyMacReader;
        std::memcpy(entry.rawCode.data(), vuCode, codeSize);
        entry.fastPairs = side.pairs;
        const size_t decodedBytes = sizeof(DecodedInstructionPair) * kMaxDecodedPairs;
        if (entry.decodedStorage.size() != decodedBytes)
            entry.decodedStorage.resize(decodedBytes);
        std::memcpy(entry.decodedStorage.data(), m_decodedCodeCache.data(), decodedBytes);
        entry.valid = true;
        side.activeCacheSlot = static_cast<int>(victim);
    }

    static const bool s_logAnalysis = []()
    {
        const char *p = std::getenv("PS2X_PROFILE");
        return (p && p[0] == '1') || vu1DumpEnabled();
    }();
    if (s_logAnalysis)
    {
        static std::mutex s_seenMutex;
        static std::unordered_set<uint64_t> s_seenHashes;
        std::lock_guard<std::mutex> lock(s_seenMutex);
        if (s_seenHashes.insert(side.codeHash64).second)
        {
            std::cout << "[vu1:fast] hash=" << hexHash16(side.codeHash64)
                      << " pairs=" << pairCount
                      << " deadFlags=" << fmacDeadFlags << "/" << fmacWritersTotal
                      << " directVf=" << vfDirectCount << "/" << vfWritesTotal
                      << " statusReader=" << (side.hasAnyStatusReader ? 1 : 0)
                      << " macReader=" << (side.hasAnyMacReader ? 1 : 0)
                      << " fastEngine=" << (vu1FastEngineEnabled() ? 1 : 0)
                      << std::endl;
        }
    }
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    const FastInterpreterSideState &side = fastSideStateFor(this);
    if (side.activeCacheSlot >= 0)
    {
        const auto *cachedPairs = reinterpret_cast<const DecodedInstructionPair *>(
            side.programCache[static_cast<size_t>(side.activeCacheSlot)].decodedStorage.data());
        return cachedPairs[pairIndex];
    }
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    fastSideStateFor(this).lastStartPc = m_state.pc;
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    static const bool s_vuProf = []() {
        const char *e = std::getenv("PS2X_PROFILE");
        return e && e[0] == '1';
    }();
    const bool dumpEnabled = (m_unit == Unit::VU1) && vu1DumpEnabled();
    const bool fastEngine = vu1FastEngineEnabled();
    static uint64_t s_profVu1Ns = 0, s_profVu1Calls = 0, s_profVu1Cycles = 0;
    static uint64_t s_profVu0Ns = 0, s_profVu0Calls = 0, s_profVu0Cycles = 0;
    static auto s_profLast = std::chrono::steady_clock::now();
    const bool needTiming = s_vuProf || dumpEnabled;
    const auto profT0 = needTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t profStartCyc = m_cycle;
    const uint64_t profStartXgNs = dumpEnabled ? g_vuProfXgkickNs : 0u;
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    auto recordProfAndDump = [&]()
    {
        if (!needTiming)
            return;
        const auto profT1 = std::chrono::steady_clock::now();
        const uint64_t runNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(profT1 - profT0).count());
        const uint64_t runCycles = m_cycle - profStartCyc;
        if (dumpEnabled)
        {
            const uint64_t runXgNs = g_vuProfXgkickNs >= profStartXgNs ? (g_vuProfXgkickNs - profStartXgNs) : 0u;
            const FastInterpreterSideState &st = fastSideStateFor(this);
            const uint64_t h = st.analysisValid ? st.codeHash64 : fnv1aHash64(vuCode, codeSize);
            Vu1DumpTracker::instance().record(h, st.lastStartPc, runCycles, runNs, runXgNs);
        }
        if (s_vuProf)
        {
            if (m_unit == Unit::VU1)
            {
                s_profVu1Ns += runNs;
                ++s_profVu1Calls;
                s_profVu1Cycles += runCycles;
            }
            else
            {
                s_profVu0Ns += runNs;
                ++s_profVu0Calls;
                s_profVu0Cycles += runCycles;
            }
            if (std::chrono::duration_cast<std::chrono::milliseconds>(profT1 - s_profLast).count() >= 1000)
            {
                const double wallMs = std::chrono::duration<double, std::milli>(profT1 - s_profLast).count();
                const double xgMs = g_vuProfXgkickNs / 1e6;
                const double vu1TotMs = s_profVu1Ns / 1e6;
                const double vu1SelfMs = std::max(0.0, vu1TotMs - xgMs);
                const double vu0Ms = s_profVu0Ns / 1e6;
                std::cout << "[prof:vu1] wall=" << wallMs << "ms vu1Total=" << vu1TotMs
                          << "ms xgkick=" << xgMs << "ms vu1Self=" << vu1SelfMs
                          << "ms calls=" << s_profVu1Calls << " cyc=" << s_profVu1Cycles
                          << " selfMhz=" << (s_profVu1Cycles / std::max(1.0, vu1SelfMs * 1e3))
                          << " | vu0Ms=" << vu0Ms << "ms vu0Calls=" << s_profVu0Calls
                          << " vu0Cyc=" << s_profVu0Cycles
                          << " vu0Mhz=" << (s_profVu0Cycles / std::max(1.0, vu0Ms * 1e3))
                          << std::endl;
                s_profVu1Ns = 0; g_vuProfXgkickNs = 0; s_profVu1Calls = 0; s_profVu1Cycles = 0;
                s_profVu0Ns = 0; s_profVu0Calls = 0; s_profVu0Cycles = 0;
                s_profLast = profT1;
            }
        }
        else if (dumpEnabled)
        {
            g_vuProfXgkickNs = 0u;
        }
    };

#if defined(__SSE4_1__)
    unsigned int previousMxcsr = 0u;
    bool changedMxcsr = false;
    int previousRoundingMode = -1;
    bool changedRoundingMode = false;
    if (fastEngine)
    {
        previousMxcsr = _mm_getcsr();
        if ((previousMxcsr & _MM_ROUND_MASK) != _MM_ROUND_TOWARD_ZERO)
        {
            _mm_setcsr((previousMxcsr & ~_MM_ROUND_MASK) | _MM_ROUND_TOWARD_ZERO);
            changedMxcsr = true;
        }
    }
    else
    {
        previousRoundingMode = std::fegetround();
        changedRoundingMode = (std::fesetround(FE_TOWARDZERO) == 0);
    }
#else
    const int previousRoundingMode = std::fegetround();
    bool changedRoundingMode = false;
    if (!fastEngine || previousRoundingMode != FE_TOWARDZERO)
        changedRoundingMode = (std::fesetround(FE_TOWARDZERO) == 0);
#endif
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;

    FastInterpreterSideState &side = fastSideStateFor(this);
    ActivePipelineMasks localMasks{};
    localMasks.owner = this;
    if (!fastEngine || !side.pipelinesClean)
    {
        for (uint32_t i = 0u; i < kMaxFlagEntries; ++i)
            if (m_flagPipeline[i].valid)
                localMasks.flag |= (1u << i);
        for (uint32_t i = 0u; i < m_efu.size(); ++i)
            if (m_efu[i].valid)
                localMasks.efu |= (1u << i);
        for (uint32_t i = 0u; i < kMaxPendingStores; ++i)
            if (m_storePipeline[i].valid)
                localMasks.store |= (1u << i);
        for (uint32_t i = 0u; i < kMaxPendingVfWrites; ++i)
            if (m_vfWritePipeline[i].valid)
                localMasks.vf |= (1u << i);
        for (uint32_t i = 0u; i < kMaxPendingViWrites; ++i)
            if (m_viWritePipeline[i].valid)
                localMasks.vi |= (1u << i);
        for (uint32_t i = 0u; i < kMaxPendingAccWrites; ++i)
            if (m_accWritePipeline[i].valid)
                localMasks.acc |= (1u << i);
    }
    side.pipelinesClean = false;
    ActivePipelineMasksScope activeMasksScope(&localMasks);
    SkipFmacFlagsScope skipFlagsScope;

    const bool useDecodedCache =
        memory != nullptr &&
        ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
         (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (useDecodedCache)
    {
        const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
        if (!m_decodedCodeCacheValid ||
            m_cachedVuCode != vuCode ||
            m_cachedMemory != memory ||
            m_cachedCodeSize != codeSize ||
            m_cachedCodeGeneration != generation ||
            !side.analysisValid)
        {
            rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
        }
    }

    uint64_t dumpHash64 = 0u;
    const uint32_t dumpStartPc = side.lastStartPc;
    if (dumpEnabled)
    {
        dumpHash64 = useDecodedCache ? side.codeHash64 : fnv1aHash64(vuCode, codeSize);
        Vu1DumpTracker::instance().ensureDumped(dumpHash64, dumpStartPc, vuCode, codeSize);
    }

    // Phase B2.2/B2.3: AOT C++20 SIMD dispatch (zero stack overhead on non-verify hot path)
    const bool localMasksAllZero =
        (localMasks.flag | localMasks.efu | localMasks.store |
         localMasks.vf | localMasks.vi | localMasks.acc) == 0u;
    const bool aotEligible =
        (m_unit == Unit::VU1) &&
        useDecodedCache &&
        vu1AotEnabled() &&
        !m_state.dBitEnabled &&
        !m_state.tBitEnabled &&
        side.analysisValid &&
        vu1_aot::hasCompiled(side.codeHash64) &&
        localMasksAllZero &&
        !m_fdiv.valid &&
        !m_xgkick.active &&
        !m_state.branchPending &&
        !m_state.ebit &&
        !m_state.haltAfterDelaySlot;

    const bool aotVerify = aotEligible && vu1AotVerifyEnabled();

    if (aotEligible && !aotVerify) [[likely]]
    {
        struct AotGifCtx
        {
            PS2Memory *mem;
            GS *gsPtr;
            bool xgProf;
        };
        static const bool s_aotXgProf = []() {
            const char *e = std::getenv("PS2X_PROFILE");
            return (e && e[0] == '1') || vu1DumpEnabled();
        }();
        AotGifCtx gifCtx{memory, &gs, s_aotXgProf};
        auto submitGifFn = [](void *rawCtx, const uint8_t *pkt, uint32_t bytes)
        {
            auto *c = static_cast<AotGifCtx *>(rawCtx);
            const auto xt0 = c->xgProf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (c->mem)
                c->mem->submitGifPacket(GifPathId::Path1, pkt, bytes);
            else
                c->gsPtr->processGIFPacket(pkt, bytes);
            if (c->xgProf)
                g_vuProfXgkickNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - xt0).count());
        };
        uint64_t aotCycles = 0u;
        bool aotEnded = false;
        if (vu1_aot::runCompiled(side.codeHash64, m_state, vuData, dataSize, m_state.pc, maxCycles, aotCycles, aotEnded, submitGifFn, &gifCtx))
        {
            m_cycle += aotCycles;
            m_state.cycles = m_cycle;
            m_workingClip = m_state.clip;
            if (aotEnded)
            {
                side.pipelinesClean = true;
                m_state.ebit = false;
                m_state.haltAfterDelaySlot = false;
                m_pendingHaltD = false;
                m_pendingHaltT = false;
            }
            else
            {
                static int s_aotBudgetLog = 0;
                if (s_aotBudgetLog < 10)
                {
                    ++s_aotBudgetLog;
                    std::cout << "[vu1:aot:budget] hash=" << hexHash16(side.codeHash64)
                              << " pc=0x" << std::hex << m_state.pc << std::dec
                              << " maxCyc=" << maxCycles << "\n";
                }
            }
#if defined(__SSE4_1__)
            if (changedMxcsr)
                _mm_setcsr(previousMxcsr);
            else if (changedRoundingMode && previousRoundingMode != -1)
                std::fesetround(previousRoundingMode);
#else
            if (changedRoundingMode && previousRoundingMode != -1)
                std::fesetround(previousRoundingMode);
#endif
            recordProfAndDump();
            return;
        }
    }

    struct AotVerifyContext
    {
        VU1State aotState{};
        std::vector<uint8_t> aotVuData;
        std::vector<std::vector<uint8_t>> aotPackets;
        std::vector<std::vector<uint8_t>> interpPackets;
        uint32_t startPc = 0u;
        bool ran = false;
    };
    std::unique_ptr<AotVerifyContext> verifyCtx;
    if (aotVerify) [[unlikely]]
    {
        verifyCtx = std::make_unique<AotVerifyContext>();
        verifyCtx->startPc = m_state.pc;
        verifyCtx->aotState = m_state;
        verifyCtx->aotVuData.assign(vuData, vuData + dataSize);
        auto captureAotGifFn = [](void *rawCtx, const uint8_t *pkt, uint32_t bytes)
        {
            static_cast<AotVerifyContext *>(rawCtx)->aotPackets.emplace_back(pkt, pkt + bytes);
        };
        uint64_t aotCycles = 0u;
        bool aotEnded = false;
        verifyCtx->ran = vu1_aot::runCompiled(
            side.codeHash64, verifyCtx->aotState, verifyCtx->aotVuData.data(), dataSize,
            verifyCtx->startPc, maxCycles, aotCycles, aotEnded, captureAotGifFn, verifyCtx.get());
        if (verifyCtx->ran)
            t_verifyInterpPackets = &verifyCtx->interpPackets;
    }

    commitReadyPipelines();
    DecodedInstructionPair fallbackDecoded{};

    const bool canUseFastAnalysis = fastEngine && useDecodedCache && side.analysisValid && m_unit == Unit::VU1;
    const DecodedInstructionPair *activeDecodedBase = m_decodedCodeCache.data();
    const PairFastInfo *activeFastBase = side.pairs.data();
    if (useDecodedCache && side.activeCacheSlot >= 0)
    {
        const CachedProgramEntry &entry = side.programCache[static_cast<size_t>(side.activeCacheSlot)];
        activeDecodedBase = reinterpret_cast<const DecodedInstructionPair *>(entry.decodedStorage.data());
        activeFastBase = entry.fastPairs.data();
    }

    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        if (m_state.pc + 8u > codeSize)
            break;

        const DecodedInstructionPair *decodedPtr = nullptr;
        const PairFastInfo *fastPair = nullptr;
        if (useDecodedCache && (m_state.pc & 7u) == 0u) [[likely]]
        {
            const uint32_t pairIndex = m_state.pc >> 3;
            if (pairIndex < kMaxDecodedPairs) [[likely]]
            {
                decodedPtr = &activeDecodedBase[pairIndex];
                if (canUseFastAnalysis && pairIndex < side.pairCount) [[likely]]
                    fastPair = &activeFastBase[pairIndex];
            }
        }
        if (!decodedPtr) [[unlikely]]
        {
            fallbackDecoded = decodeInstructionPair(vuCode, m_state.pc);
            decodedPtr = &fallbackDecoded;
        }
        const DecodedInstructionPair &decoded = *decodedPtr;

        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved) [[unlikely]]
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        while (readyCycle > m_cycle)
        {
            if (readyCycle >= budgetEnd)
            {
                advanceTo(budgetEnd);
                break;
            }
            advanceTo(readyCycle);
            readyCycle = calculatePairReadyCycle(decoded);
        }
        if (m_cycle >= budgetEnd)
            break;

        const uint8_t fastFlags = fastPair ? fastPair->flags : PairFastInfo::kNeedsFmacFlags;
        t_vu1SkipFmacFlags = fastPair != nullptr && (fastFlags & PairFastInfo::kNeedsFmacFlags) == 0u;

        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        const uint32_t viWriteMask = decoded.lowerUsage.viWrite & 0xFFFEu;
        const bool directVi = (fastFlags & PairFastInfo::kDirectVi) != 0u;
        if (viWriteMask != 0u)
        {
            writtenVi = static_cast<uint8_t>(std::countr_zero(viWriteMask));
            if (!directVi || decoded.lowerUsage.delaysNextBranchRead)
                oldVi = m_state.vi[writtenVi];
        }

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        const bool hasAccWrite = decoded.upperUsage.accWrite != 0u;

        const bool directUpperVf = hasUpperWrite && (fastFlags & PairFastInfo::kDirectUpperVf) != 0u;
        const bool directLowerVf = hasDistinctLowerWrite && (fastFlags & PairFastInfo::kDirectLowerVf) != 0u;
        const bool directAcc = hasAccWrite && (fastFlags & PairFastInfo::kDirectAcc) != 0u;

        float oldUpperVf[4];
        float oldLowerVf[4];
        float oldAcc[4];
        if (hasUpperWrite && (!directUpperVf || decoded.upperVfShadowReg != 0u))
            std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
        if (hasDistinctLowerWrite && !directLowerVf)
            std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (hasAccWrite && !directAcc)
            std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

        const bool outerBranchNow = m_state.branchPending && m_state.branchDelay == 0u;
        const uint32_t outerBranchTarget = m_state.branchTarget & microAddressMask();
        const bool upperIsNop = fastPair ? ((fastFlags & PairFastInfo::kUpperIsNop) != 0u) : isUpperNop(decoded.upper);
        const bool lowerIsNop = fastPair ? ((fastFlags & PairFastInfo::kLowerIsNop) != 0u) : (decoded.lower == 0u || decoded.lower == 0x8000033Cu);

        if (decoded.iBit)
        {
            if (!upperIsNop)
                execUpper(decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = normalizeOperand(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float upperVf[4];
            if (!upperIsNop)
                execUpper(decoded.upper);
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldUpperVf,
                        sizeof(oldUpperVf));
            if (!lowerIsNop)
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            if (!upperIsNop)
                execUpper(decoded.upper);
            if (!lowerIsNop)
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        if (hasUpperWrite)
        {
            if (directUpperVf)
            {
                if (localMasks.vf != 0u) [[unlikely]]
                {
                    const uint64_t seq = ++m_nextWriteSequence;
                    for (uint32_t component = 0; component < 4u; ++component)
                    {
                        if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                            m_vfLatestWrite[upperWrite.reg][component] = seq;
                    }
                }
            }
            else
            {
                const uint32_t latency =
                    decoded.upperUsage.vfLatency != 0u
                        ? decoded.upperUsage.vfLatency
                        : decoded.upperUsage.latency;
                queueVfWrite(upperWrite.reg, upperWrite.lanes, m_state.vf[upperWrite.reg], latency);
                std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            }
        }
        if (hasDistinctLowerWrite)
        {
            if (directLowerVf)
            {
                if (localMasks.vf != 0u) [[unlikely]]
                {
                    const uint64_t seq = ++m_nextWriteSequence;
                    for (uint32_t component = 0; component < 4u; ++component)
                    {
                        if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                            m_vfLatestWrite[lowerWrite.reg][component] = seq;
                    }
                }
            }
            else
            {
                const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                             ? decoded.lowerUsage.vfLatency
                                             : decoded.lowerUsage.latency;
                queueVfWrite(lowerWrite.reg, lowerWrite.lanes, m_state.vf[lowerWrite.reg], latency);
                std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            }
        }
        if (hasAccWrite)
        {
            if (directAcc)
            {
                if (localMasks.acc != 0u) [[unlikely]]
                {
                    const uint64_t seq = ++m_nextWriteSequence;
                    for (uint32_t component = 0; component < 4u; ++component)
                    {
                        if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
                            m_accLatestWrite[component] = seq;
                    }
                }
            }
            else
            {
                // ACC is forwarded to the next upper instruction. Its arithmetic
                // flags still use the normal four-cycle FMAC timeline.
                queueAccWrite(decoded.upperUsage.accWrite, m_state.acc,
                              kAccForwardLatency);
                std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
            }
        }
        if (writtenVi != 0u)
        {
            if (directVi)
            {
                m_state.vi[writtenVi] = static_cast<int16_t>(m_state.vi[writtenVi]);
                if (localMasks.vi != 0u) [[unlikely]]
                    m_viLatestWrite[writtenVi] = ++m_nextWriteSequence;
            }
            else
            {
                const int32_t newVi = m_state.vi[writtenVi];
                m_state.vi[writtenVi] = oldVi;
                const uint32_t latency =
                    decoded.lowerUsage.viLatency != 0u
                        ? decoded.lowerUsage.viLatency
                        : decoded.lowerUsage.latency;
                queueViWrite(writtenVi, newVi, latency);
            }
        }

        markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (outerBranchNow)
        {
            m_state.pc = outerBranchTarget;
            if (m_state.branchPending && m_state.branchDelay > 0u)
            {
                --m_state.branchDelay;
            }
            else
            {
                m_state.branchPending = false;
            }
        }
        else if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        if (fastEngine &&
            !m_xgkick.active &&
            !m_fdiv.valid &&
            (localMasks.flag | localMasks.efu | localMasks.store |
             localMasks.vf | localMasks.vi | localMasks.acc) == 0u) [[likely]]
        {
            ++m_cycle;
            m_state.cycles = m_cycle;
        }
        else
        {
            advanceOneCycle();
        }
        if (programEnded)
            break;
    }

    if (programEnded)
    {
        flushPipelines();
        side.pipelinesClean = true;
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    else if (!m_stopRequested && m_cycle >= budgetEnd)
    {
        static int s_budgetLog = 0;
        if (s_budgetLog < 10)
        {
            ++s_budgetLog;
            std::cout << "[vu1:budget] pc=0x" << std::hex << m_state.pc
                      << " top=0x" << m_state.top << " itop=0x" << m_state.itop
                      << std::dec << " maxCyc=" << maxCycles << "\n";
        }
    }

    if (verifyCtx && verifyCtx->ran) [[unlikely]]
    {
        t_verifyInterpPackets = nullptr;
        static uint64_t s_verifyCalls = 0u;
        static uint64_t s_verifyMismatches = 0u;
        ++s_verifyCalls;
        const VU1State &verifyAotState = verifyCtx->aotState;
        std::string diffField;
        if (std::memcmp(verifyAotState.vf, m_state.vf, sizeof(m_state.vf)) != 0)
            diffField = "vf";
        else if (std::memcmp(verifyAotState.acc, m_state.acc, sizeof(m_state.acc)) != 0)
            diffField = "acc";
        else if (std::memcmp(verifyAotState.vi, m_state.vi, sizeof(m_state.vi)) != 0)
            diffField = "vi";
        else if (std::memcmp(&verifyAotState.q, &m_state.q, sizeof(float)) != 0)
            diffField = "q";
        else if (std::memcmp(&verifyAotState.i, &m_state.i, sizeof(float)) != 0)
            diffField = "i";
        else if (std::memcmp(&verifyAotState.p, &m_state.p, sizeof(float)) != 0)
            diffField = "p";
        else if (verifyAotState.r != m_state.r)
            diffField = "r";
        else if ((verifyAotState.clip & 0xFFFFFFu) != (m_state.clip & 0xFFFFFFu))
            diffField = "clip";
        else if (verifyAotState.pc != m_state.pc)
            diffField = "pc";
        else if (std::memcmp(verifyCtx->aotVuData.data(), vuData, dataSize) != 0)
            diffField = "vuData";
        else if (verifyCtx->aotPackets.size() != verifyCtx->interpPackets.size())
            diffField = "xgkickCount";
        else
        {
            for (size_t pi = 0; pi < verifyCtx->aotPackets.size(); ++pi)
            {
                if (verifyCtx->aotPackets[pi] != verifyCtx->interpPackets[pi])
                {
                    diffField = "xgkickPacket[" + std::to_string(pi) + "]";
                    break;
                }
            }
        }
        if (!diffField.empty())
        {
            ++s_verifyMismatches;
            if (s_verifyMismatches <= 20u)
            {
                std::cout << "[vu1:aot:verify:MISMATCH] #" << s_verifyMismatches
                          << " hash=" << hexHash16(side.codeHash64)
                          << " startPC=0x" << std::hex << verifyCtx->startPc
                          << " field=" << diffField
                          << " aotPc=0x" << verifyAotState.pc << " intPc=0x" << m_state.pc
                          << " aotClip=0x" << verifyAotState.clip << " intClip=0x" << m_state.clip
                          << std::dec << " aotPkts=" << verifyCtx->aotPackets.size()
                          << " intPkts=" << verifyCtx->interpPackets.size() << std::endl;
                if (diffField == "vf")
                {
                    for (int r = 0; r < 32; ++r)
                    {
                        if (std::memcmp(verifyAotState.vf[r], m_state.vf[r], 16) != 0)
                        {
                            uint32_t a[4], b[4];
                            std::memcpy(a, verifyAotState.vf[r], 16);
                            std::memcpy(b, m_state.vf[r], 16);
                            std::cout << "  vf[" << r << "] aot=(" << std::hex
                                      << a[0] << "," << a[1] << "," << a[2] << "," << a[3]
                                      << ") int=(" << b[0] << "," << b[1] << "," << b[2] << "," << b[3]
                                      << ")" << std::dec << std::endl;
                            break;
                        }
                    }
                }
                else if (diffField == "vi")
                {
                    for (int r = 0; r < 16; ++r)
                    {
                        if (verifyAotState.vi[r] != m_state.vi[r])
                        {
                            std::cout << "  vi[" << r << "] aot=" << verifyAotState.vi[r]
                                      << " int=" << m_state.vi[r] << std::endl;
                            break;
                        }
                    }
                }
                else if (diffField == "vuData")
                {
                    for (uint32_t off = 0; off < dataSize; off += 4u)
                    {
                        uint32_t a = 0u, b = 0u;
                        std::memcpy(&a, verifyCtx->aotVuData.data() + off, 4);
                        std::memcpy(&b, vuData + off, 4);
                        if (a != b)
                        {
                            std::cout << "  vuData[0x" << std::hex << off << "] aot=0x" << a
                                      << " int=0x" << b << std::dec << std::endl;
                            break;
                        }
                    }
                }
            }
        }
        else if ((s_verifyCalls % 5000u) == 0u || s_verifyCalls == 1u)
        {
            std::cout << "[vu1:aot:verify] verified=" << s_verifyCalls
                      << " mismatches=" << s_verifyMismatches << std::endl;
        }
    }
    m_state.cycles = m_cycle;
#if defined(__SSE4_1__)
    if (changedMxcsr)
        _mm_setcsr(previousMxcsr);
    else if (changedRoundingMode && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
#else
    if (changedRoundingMode && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
#endif
    recordProfAndDump();
}
