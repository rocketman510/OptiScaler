#include "pch.h"
#include "InputCollection.h"
#include <Util.h>

#include <thread>
#include <algorithm>
#include <intrin.h>

void InputCollection::writeLiveSinks()
{
    const uint64_t packed = (uint64_t) cumulativeX | ((uint64_t) cumulativeY << 32);

    // Single aligned 64-bit store, so the GPU never sees x and y from different events
    for (auto sink : liveSinks)
        *sink = packed;

    // Flush the write-combining buffers so the value reaches memory right away
    _mm_sfence();
}

void InputCollection::addNewDelta(InputDelta delta)
{
    {
        const auto lockStart = Util::GetTimestamp();
        LOG_TRACE("[ReprojectionInput] addNewDelta lock.begin delta=({}, {})", delta.x, delta.y);
        std::unique_lock<std::shared_mutex> lock(mutex);
        const auto lockWaitNs = Util::GetTimestamp() - lockStart;
        if (lockWaitNs > 1000000)
            LOG_WARN("[ReprojectionInput] addNewDelta lock waited {} ns", lockWaitNs);

        for (auto& inputDelta : simToPresentDeltas)
        {
            inputDelta += delta;
        }

        cumulativeX += (uint32_t) delta.x;
        cumulativeY += (uint32_t) delta.y;
        writeLiveSinks();
    }

    const auto simLockStart = Util::GetTimestamp();
    LOG_TRACE("[ReprojectionInput] addNewDelta sim-lock.begin");
    std::unique_lock<std::shared_mutex> lock(simDeltasMutex);
    const auto simLockWaitNs = Util::GetTimestamp() - simLockStart;
    if (simLockWaitNs > 1000000)
        LOG_WARN("[ReprojectionInput] addNewDelta sim-lock waited {} ns", simLockWaitNs);
    inProgressSimToSimDelta += delta;
}

InputDelta InputCollection::readSimsDelta(uint64_t frameId)
{
    std::shared_lock<std::shared_mutex> lock(simDeltasMutex);

    auto index = frameId % 8;
    return simToSimDeltas[index];
}

void InputCollection::startCollectingForFrame(uint64_t frameId)
{
    {
        const auto lockStart = Util::GetTimestamp();
        LOG_TRACE("[ReprojectionInput] startCollectingForFrame lock.begin frame={}", frameId);
        std::unique_lock<std::shared_mutex> lock(mutex);
        const auto lockWaitNs = Util::GetTimestamp() - lockStart;
        if (lockWaitNs > 1000000)
            LOG_WARN("[ReprojectionInput] startCollectingForFrame lock waited {} ns", lockWaitNs);

        if (frameId == lastSimFrameId)
            return;

        lastSimFrameId = frameId;

        auto index = frameId % 8;
        simToPresentDeltas[index] = { 0, 0, Util::GetTimestamp() };
        simStartCumulative[index] = { (int32_t) cumulativeX, (int32_t) cumulativeY };
    }

    const auto simLockStart = Util::GetTimestamp();
    LOG_TRACE("[ReprojectionInput] startCollectingForFrame sim-lock.begin frame={}", frameId);
    std::unique_lock<std::shared_mutex> lock(simDeltasMutex);
    const auto simLockWaitNs = Util::GetTimestamp() - simLockStart;
    if (simLockWaitNs > 1000000)
        LOG_WARN("[ReprojectionInput] startCollectingForFrame sim-lock waited {} ns", simLockWaitNs);

    auto index = frameId % 8;
    simToSimDeltas[index] = inProgressSimToSimDelta;
    inProgressSimToSimDelta = { 0, 0 };
}

InputDelta InputCollection::readDeltaSinceSim(uint64_t frameId)
{
    const auto lockStart = Util::GetTimestamp();
    LOG_TRACE("[ReprojectionInput] readDeltaSinceSim lock.begin frame={}", frameId);
    std::shared_lock<std::shared_mutex> lock(mutex);
    const auto lockWaitNs = Util::GetTimestamp() - lockStart;
    LOG_TRACE("[ReprojectionInput] readDeltaSinceSim lock.acquired frame={} waitedNs={}", frameId, lockWaitNs);

    auto index = frameId % 8;
    return simToPresentDeltas[index];
}

DirectX::XMINT2 InputCollection::readCumulativeAtSim(uint64_t frameId)
{
    std::shared_lock<std::shared_mutex> lock(mutex);

    auto index = frameId % 8;
    return simStartCumulative[index];
}

void InputCollection::registerLiveSink(void* sink)
{
    if (sink == nullptr)
        return;

    std::unique_lock<std::shared_mutex> lock(mutex);

    liveSinks.push_back((volatile uint64_t*) sink);
    writeLiveSinks();
}

void InputCollection::unregisterLiveSink(void* sink)
{
    std::unique_lock<std::shared_mutex> lock(mutex);
    std::erase(liveSinks, (volatile uint64_t*) sink);
}
