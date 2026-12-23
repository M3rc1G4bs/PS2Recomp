#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <ps2_log.h>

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
    m_vfReady = {};
    m_viReady = {};
    m_accReady = {};
    m_vfLatestWrite = {};
    m_viLatestWrite = {};
    m_accLatestWrite = {};
    m_nextWriteSequence = 0;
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
void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;
    static const bool s_xgProf = []() {
        const char *e = std::getenv("PS2X_PROFILE");
        return e && e[0] == '1';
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
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((access.lanes & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_vfReady[access.reg][component]);
            }
        }
        uint32_t viReadMask = usage->viRead & 0xFFFEu;
        while (viReadMask != 0u)
        {
            const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viReadMask));
            viReadMask &= viReadMask - 1u;
            ready = std::max(ready, m_viReady[reg]);
        }
        if (usage->accRead != 0u)
        {
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((usage->accRead & laneForComponent(component)) != 0u)
                    ready = std::max(ready, m_accReady[component]);
            }
        }
    }

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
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
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[lowerWrite.reg][component] = readyCycle;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        const uint64_t readyCycle = m_cycle + latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[upperWrite.reg][component] = readyCycle;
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
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
                m_accReady[component] = accReadyCycle;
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
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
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
    static uint64_t s_profNs = 0, s_profCalls = 0, s_profCycles = 0;
    static auto s_profLast = std::chrono::steady_clock::now();
    const auto profT0 = s_vuProf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t profStartCyc = m_cycle;
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    const int previousRoundingMode = std::fegetround();
    const bool useVuRounding = std::fesetround(FE_TOWARDZERO) == 0;
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;

    ActivePipelineMasks localMasks{};
    localMasks.owner = this;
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
    ActivePipelineMasksScope activeMasksScope(&localMasks);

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
            m_cachedCodeGeneration != generation)
        {
            rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
        }
    }

    commitReadyPipelines();
    DecodedInstructionPair fallbackDecoded{};

    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        if (m_state.pc + 8u > codeSize)
            break;

        const DecodedInstructionPair *decodedPtr = nullptr;
        if (useDecodedCache && (m_state.pc & 7u) == 0u) [[likely]]
        {
            const uint32_t pairIndex = m_state.pc >> 3;
            if (pairIndex < kMaxDecodedPairs) [[likely]]
                decodedPtr = &m_decodedCodeCache[pairIndex];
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

        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        const uint32_t viWriteMask = decoded.lowerUsage.viWrite & 0xFFFEu;
        if (viWriteMask != 0u)
        {
            writtenVi = static_cast<uint8_t>(std::countr_zero(viWriteMask));
            oldVi = m_state.vi[writtenVi];
        }

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        const bool hasAccWrite = decoded.upperUsage.accWrite != 0u;
        float oldUpperVf[4];
        float oldLowerVf[4];
        float oldAcc[4];
        if (hasUpperWrite)
            std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
        if (hasDistinctLowerWrite)
            std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (hasAccWrite)
            std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

        const bool outerBranchNow = m_state.branchPending && m_state.branchDelay == 0u;
        const uint32_t outerBranchTarget = m_state.branchTarget & microAddressMask();
        const bool upperIsNop = isUpperNop(decoded.upper);
        const bool lowerIsNop = decoded.lower == 0u || decoded.lower == 0x8000033Cu;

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
            const uint32_t latency =
                decoded.upperUsage.vfLatency != 0u
                    ? decoded.upperUsage.vfLatency
                    : decoded.upperUsage.latency;
            queueVfWrite(upperWrite.reg, upperWrite.lanes, m_state.vf[upperWrite.reg], latency);
            std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
        }
        if (hasDistinctLowerWrite)
        {
            const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                         ? decoded.lowerUsage.vfLatency
                                         : decoded.lowerUsage.latency;
            queueVfWrite(lowerWrite.reg, lowerWrite.lanes, m_state.vf[lowerWrite.reg], latency);
            std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
        }
        if (hasAccWrite)
        {
            // ACC is forwarded to the next upper instruction. Its arithmetic
            // flags still use the normal four-cycle FMAC timeline.
            queueAccWrite(decoded.upperUsage.accWrite, m_state.acc,
                          kAccForwardLatency);
            std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
        }
        if (writtenVi != 0u)
        {
            const int32_t newVi = m_state.vi[writtenVi];
            m_state.vi[writtenVi] = oldVi;
            const uint32_t latency =
                decoded.lowerUsage.viLatency != 0u
                    ? decoded.lowerUsage.viLatency
                    : decoded.lowerUsage.latency;
            queueViWrite(writtenVi, newVi, latency);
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

        advanceOneCycle();
        if (programEnded)
            break;
    }

    if (programEnded)
    {
        flushPipelines();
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
    m_state.cycles = m_cycle;
    if (useVuRounding && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
    if (s_vuProf)
    {
        const auto profT1 = std::chrono::steady_clock::now();
        s_profNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(profT1 - profT0).count());
        ++s_profCalls;
        s_profCycles += (m_cycle - profStartCyc);
        if (std::chrono::duration_cast<std::chrono::milliseconds>(profT1 - s_profLast).count() >= 1000)
        {
            const double wallMs = std::chrono::duration<double, std::milli>(profT1 - s_profLast).count();
            const double xgMs = g_vuProfXgkickNs / 1e6;
            const double vuSelfMs = (s_profNs / 1e6) - xgMs;
            std::cout << "[prof:vu1] wall=" << wallMs << "ms vu1Total=" << (s_profNs / 1e6)
                      << "ms xgkick=" << xgMs << "ms vu1Self=" << vuSelfMs
                      << "ms calls=" << s_profCalls << " cyc=" << s_profCycles
                      << " selfMhz=" << (s_profCycles / (std::max(1.0, vuSelfMs * 1e3)))
                      << " unit=" << (m_unit == Unit::VU1 ? "VU1" : "VU0") << std::endl;
            s_profNs = 0; g_vuProfXgkickNs = 0; s_profCalls = 0; s_profCycles = 0; s_profLast = profT1;
        }
    }
}
