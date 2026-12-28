#include "pch.h"
#include "IFGFeature_Dx12.h"
#include <State.h>
#include <Config.h>

#include <hudfix/Hudfix_Dx12.h>
#include <misc/DeferredRelease.h>

#include <magic_enum.hpp>
#include <array>
#include <string_view>
#include <thread>

class ResourceLockDiagnostics
{
    static constexpr uint64_t ReservedSequence = UINT64_MAX;
    static constexpr uint64_t OverlapFlag = uint64_t { 1 } << 63;
    static constexpr uint64_t TicketMask = ~OverlapFlag;
    static constexpr size_t EventCapacity = 2048;
    static constexpr uint64_t StallThresholdMs = 500;

    enum class EventKind : uint32_t
    {
        ReadBegin,
        ReadAcquired,
        BatchReadBegin,
        BatchReadAcquired,
        WriterBegin,
        WriterAcquired,
        OverlapDetected,
        OverlapResolved,
        CycleSuspected,
        PendingReadCollision,
        PresentExit
    };

    enum class Operation : uint32_t
    {
        GetResource = 1,
        GetReprojectionResources,
        NewFrame,
        ReleaseResourceCopies,
        ForgetDevice,
        SetResource
    };

    struct EventSlot
    {
        std::atomic<uint64_t> published { ReservedSequence };
        std::atomic<uint64_t> timestampMs {};
        std::atomic<uint64_t> elapsedMs {};
        std::atomic<uint64_t> relatedSequence {};
        std::atomic<uintptr_t> instance {};
        std::atomic<uint32_t> threadId {};
        std::atomic<uint64_t> frame {};
        std::atomic<uint32_t> slot {};
        std::atomic<uint32_t> event {};
        std::atomic<uint32_t> operation {};
        std::atomic<uint32_t> resource { UINT32_MAX };
        std::atomic<uint32_t> heldReaders {};
        std::atomic<uint32_t> writerWaiters {};
    };

    struct EventSnapshot
    {
        uint64_t sequence {};
        uint64_t timestampMs {};
        uint64_t elapsedMs {};
        uint64_t relatedSequence {};
        uintptr_t instance {};
        uint32_t threadId {};
        uint64_t frame {};
        uint32_t slot {};
        EventKind event {};
        uint32_t operation {};
        uint32_t resource { UINT32_MAX };
        uint32_t heldReaders {};
        uint32_t writerWaiters {};
    };

    struct PendingRead
    {
        // The high bit marks that this secondary read overlapped a pending writer.
        // Keeping the ticket and overlap state in one atomic avoids split-state races.
        std::atomic<uint64_t> state {};
        std::atomic<uint64_t> startedMs {};
        std::atomic<uint64_t> candidateSinceMs {};
        std::atomic<uint64_t> reportedTicketPlusOne {};
        std::atomic<uint32_t> threadId {};
        std::atomic<uint64_t> frame {};
        std::atomic<uint32_t> resource { UINT32_MAX };
        std::atomic<uint32_t> heldReaders {};
    };

    std::atomic<uint32_t>* _writerWaiters;
    const uintptr_t _instance;
    std::array<EventSlot, EventCapacity> _events {};
    std::array<PendingRead, BUFFER_COUNT> _pendingReads {};
    std::array<uint64_t, BUFFER_COUNT> _dumpCursors {};
    std::atomic<uint64_t> _nextSequence {};
    std::atomic<uint64_t> _overlapCount {};
    std::atomic<uint64_t> _resolvedCount {};
    std::atomic<uint64_t> _stalledCount {};
    std::atomic<uint32_t> _dumpMask {};
    std::atomic<bool> _stop {};
    std::thread _worker;

    uint64_t Record(EventKind event, uint64_t frame, uint32_t slot, uint32_t operation, uint32_t resource,
                    uint32_t heldReaders, uint32_t writerWaiters, uint64_t elapsedMs = 0,
                    uint64_t relatedSequence = UINT64_MAX, uint32_t threadIdOverride = 0)
    {
        const auto sequence = _nextSequence.fetch_add(1, std::memory_order_relaxed);
        auto& target = _events[sequence % EventCapacity];

        target.published.store(ReservedSequence, std::memory_order_release);
        target.timestampMs.store(GetTickCount64(), std::memory_order_relaxed);
        target.elapsedMs.store(elapsedMs, std::memory_order_relaxed);
        target.relatedSequence.store(relatedSequence, std::memory_order_relaxed);
        target.instance.store(_instance, std::memory_order_relaxed);
        target.threadId.store(threadIdOverride == 0 ? GetCurrentThreadId() : threadIdOverride,
                              std::memory_order_relaxed);
        target.frame.store(frame, std::memory_order_relaxed);
        target.slot.store(slot, std::memory_order_relaxed);
        target.event.store(static_cast<uint32_t>(event), std::memory_order_relaxed);
        target.operation.store(operation, std::memory_order_relaxed);
        target.resource.store(resource, std::memory_order_relaxed);
        target.heldReaders.store(heldReaders, std::memory_order_relaxed);
        target.writerWaiters.store(writerWaiters, std::memory_order_relaxed);
        target.published.store(sequence, std::memory_order_release);
        return sequence;
    }

    static uint32_t WriterOperation(ResourceLockWriterKind writer)
    {
        return static_cast<uint32_t>(Operation::NewFrame) + static_cast<uint32_t>(writer);
    }

    void MarkOverlap(uint32_t slot, uint64_t ticketPlusOne, uint32_t writerCount)
    {
        auto& pending = _pendingReads[slot];
        if (pending.state.load(std::memory_order_acquire) != ticketPlusOne)
            return;

        const auto now = GetTickCount64();
        pending.candidateSinceMs.store(now, std::memory_order_relaxed);

        uint64_t expected = ticketPlusOne;
        if (!pending.state.compare_exchange_strong(expected, ticketPlusOne | OverlapFlag,
                                                   std::memory_order_acq_rel))
            return;

        const auto frame = pending.frame.load(std::memory_order_relaxed);
        const auto resource = pending.resource.load(std::memory_order_relaxed);
        const auto held = pending.heldReaders.load(std::memory_order_relaxed);
        const auto started = pending.startedMs.load(std::memory_order_relaxed);

        Record(EventKind::OverlapDetected, frame, slot, static_cast<uint32_t>(Operation::GetResource), resource,
               held, writerCount, now >= started ? now - started : 0, ticketPlusOne - 1);
        _overlapCount.fetch_add(1, std::memory_order_relaxed);
        _dumpMask.fetch_or(1u << slot, std::memory_order_release);
    }

    static const char* EventName(EventKind event)
    {
        switch (event)
        {
        case EventKind::ReadBegin: return "read.begin";
        case EventKind::ReadAcquired: return "read.acquired";
        case EventKind::BatchReadBegin: return "batch-read.begin";
        case EventKind::BatchReadAcquired: return "batch-read.acquired";
        case EventKind::WriterBegin: return "writer.begin";
        case EventKind::WriterAcquired: return "writer.acquired";
        case EventKind::OverlapDetected: return "overlap.detected";
        case EventKind::OverlapResolved: return "overlap.resolved";
        case EventKind::CycleSuspected: return "cycle.suspected";
        case EventKind::PendingReadCollision: return "pending-read.collision";
        case EventKind::PresentExit: return "present.exit";
        }
        return "unknown";
    }

    static const char* OperationName(uint32_t operation)
    {
        switch (static_cast<Operation>(operation))
        {
        case Operation::GetResource: return "GetResource";
        case Operation::GetReprojectionResources: return "GetReprojectionResources";
        case Operation::NewFrame: return "NewFrame";
        case Operation::ReleaseResourceCopies: return "ReleaseResourceCopies";
        case Operation::ForgetDevice: return "ForgetDevice";
        case Operation::SetResource: return "SetResource";
        }
        return "unknown";
    }

    bool ReadEvent(uint64_t sequence, EventSnapshot& snapshot) const
    {
        const auto& source = _events[sequence % EventCapacity];
        if (source.published.load(std::memory_order_acquire) != sequence)
            return false;

        snapshot.sequence = sequence;
        snapshot.timestampMs = source.timestampMs.load(std::memory_order_relaxed);
        snapshot.elapsedMs = source.elapsedMs.load(std::memory_order_relaxed);
        snapshot.relatedSequence = source.relatedSequence.load(std::memory_order_relaxed);
        snapshot.instance = source.instance.load(std::memory_order_relaxed);
        snapshot.threadId = source.threadId.load(std::memory_order_relaxed);
        snapshot.frame = source.frame.load(std::memory_order_relaxed);
        snapshot.slot = source.slot.load(std::memory_order_relaxed);
        snapshot.event = static_cast<EventKind>(source.event.load(std::memory_order_relaxed));
        snapshot.operation = source.operation.load(std::memory_order_relaxed);
        snapshot.resource = source.resource.load(std::memory_order_relaxed);
        snapshot.heldReaders = source.heldReaders.load(std::memory_order_relaxed);
        snapshot.writerWaiters = source.writerWaiters.load(std::memory_order_relaxed);

        return source.published.load(std::memory_order_acquire) == sequence;
    }

    void EmitEvent(const EventSnapshot& event)
    {
        const auto resourceName =
            event.resource == UINT32_MAX
                ? std::string_view("-")
                : magic_enum::enum_name(static_cast<FG_ResourceType>(event.resource));

        if (event.event == EventKind::OverlapDetected)
        {
            LOG_WARN("[REPROJECTION_LOCK_OVERLAP] seq={} timeMs={} slot={} frame={} thread={} resource={} "
                     "heldReaders={} writerWaiters={} readAgeMs={} relatedSeq={}",
                     event.sequence, event.timestampMs, event.slot, event.frame, event.threadId, resourceName,
                     event.heldReaders, event.writerWaiters, event.elapsedMs, event.relatedSequence);
            return;
        }

        if (event.event == EventKind::OverlapResolved)
        {
            LOG_WARN("[REPROJECTION_LOCK_OVERLAP_RESOLVED] seq={} timeMs={} slot={} frame={} thread={} resource={} "
                     "heldReaders={} writerWaiters={} overlapDurationMs={} relatedSeq={}",
                     event.sequence, event.timestampMs, event.slot, event.frame, event.threadId, resourceName,
                     event.heldReaders, event.writerWaiters, event.elapsedMs, event.relatedSequence);
            return;
        }

        if (event.event == EventKind::CycleSuspected)
        {
            LOG_ERROR("[REPROJECTION_LOCK_CYCLE_SUSPECTED] slot={} frame={} thread={} resource={} heldReaders={} "
                      "writerWaiters={} stalledMs={} overlaps={} resolved={} stalls={} relatedSeq={}",
                      event.slot, event.frame, event.threadId, resourceName, event.heldReaders, event.writerWaiters,
                      event.elapsedMs, _overlapCount.load(std::memory_order_relaxed),
                      _resolvedCount.load(std::memory_order_relaxed), _stalledCount.load(std::memory_order_relaxed),
                      event.relatedSequence);
            return;
        }

        if (event.event == EventKind::PendingReadCollision)
        {
            LOG_WARN("[REPROJECTION_LOCK_TRACKING_COLLISION] seq={} slot={} frame={} thread={} resource={} "
                     "heldReaders={} writerWaiters={} relatedSeq={}",
                     event.sequence, event.slot, event.frame, event.threadId, resourceName, event.heldReaders,
                     event.writerWaiters, event.relatedSequence);
            return;
        }

        LOG_WARN("[ReprojectionLockDiag] seq={} timeMs={} slot={} frame={} thread={} event={} operation={} "
                 "resource={} heldReaders={} writerWaiters={} elapsedMs={} relatedSeq={}",
                 event.sequence, event.timestampMs, event.slot, event.frame, event.threadId, EventName(event.event),
                 OperationName(event.operation), resourceName, event.heldReaders, event.writerWaiters,
                 event.elapsedMs, event.relatedSequence);
    }

    void DumpSlot(uint32_t slot)
    {
        const auto end = _nextSequence.load(std::memory_order_acquire);
        auto begin = _dumpCursors[slot];
        constexpr uint64_t MaxEventsPerDump = 256;

        if (end > begin && end - begin > EventCapacity)
            begin = end - EventCapacity;

        if (end > begin && end - begin > MaxEventsPerDump)
        {
            const auto dropped = end - begin - MaxEventsPerDump;
            begin = end - MaxEventsPerDump;
            LOG_WARN("[ReprojectionLockDiag] history truncated slot={} omittedSequenceCount={}", slot, dropped);
        }

        auto nextSequence = begin;
        for (; nextSequence < end; ++nextSequence)
        {
            const auto& entry = _events[nextSequence % EventCapacity];
            const auto published = entry.published.load(std::memory_order_acquire);
            if (published == ReservedSequence)
            {
                // A producer has reserved this sequence but has not published its payload yet.
                // Retry from here on the next watchdog tick rather than skipping it.
                _dumpMask.fetch_or(1u << slot, std::memory_order_release);
                break;
            }

            EventSnapshot event {};
            if (ReadEvent(nextSequence, event) && event.slot == slot)
                EmitEvent(event);
        }

        _dumpCursors[slot] = nextSequence;
    }

    void Watchdog()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);

        while (!_stop.load(std::memory_order_acquire))
        {
            const auto now = GetTickCount64();

            for (uint32_t slot = 0; slot < BUFFER_COUNT; ++slot)
            {
                auto& pending = _pendingReads[slot];
                const auto state = pending.state.load(std::memory_order_acquire);
                if (state == 0 || state == ReservedSequence || (state & OverlapFlag) == 0)
                    continue;

                const auto ticket = state & TicketMask;
                const auto candidateSince = pending.candidateSinceMs.load(std::memory_order_acquire);
                if (candidateSince == 0 || now < candidateSince || now - candidateSince < StallThresholdMs)
                    continue;

                const auto writers = _writerWaiters[slot].load(std::memory_order_acquire);
                if (writers == 0)
                    continue;

                uint64_t expected = 0;
                if (!pending.reportedTicketPlusOne.compare_exchange_strong(expected, ticket,
                                                                           std::memory_order_acq_rel))
                    continue;

                // If the read completed or the writer acquired its lock while the report was
                // being claimed, discard the stale candidate and permit a later ticket to report.
                if (pending.state.load(std::memory_order_acquire) != state ||
                    _writerWaiters[slot].load(std::memory_order_acquire) == 0)
                {
                    uint64_t claimedTicket = ticket;
                    pending.reportedTicketPlusOne.compare_exchange_strong(
                        claimedTicket, 0, std::memory_order_acq_rel);
                    continue;
                }

                const auto frame = pending.frame.load(std::memory_order_relaxed);
                const auto resource = pending.resource.load(std::memory_order_relaxed);
                const auto held = pending.heldReaders.load(std::memory_order_relaxed);
                const auto threadId = pending.threadId.load(std::memory_order_relaxed);
                const auto elapsed = now - candidateSince;

                Record(EventKind::CycleSuspected, frame, slot, static_cast<uint32_t>(Operation::GetResource),
                       resource, held, writers, elapsed, ticket - 1, threadId);
                _stalledCount.fetch_add(1, std::memory_order_relaxed);
                _dumpMask.fetch_or(1u << slot, std::memory_order_release);
            }

            const auto mask = _dumpMask.exchange(0, std::memory_order_acq_rel);
            for (uint32_t slot = 0; slot < BUFFER_COUNT; ++slot)
            {
                if ((mask & (1u << slot)) != 0)
                    DumpSlot(slot);
            }

            if (mask != 0)
                spdlog::default_logger()->flush();

            Sleep(25);
        }
    }

  public:
    explicit ResourceLockDiagnostics(std::atomic<uint32_t>* writerWaiters, const void* owner)
        : _writerWaiters(writerWaiters), _instance(reinterpret_cast<uintptr_t>(owner))
    {
        _worker = std::thread(&ResourceLockDiagnostics::Watchdog, this);
        SetThreadPriority(_worker.native_handle(), THREAD_PRIORITY_LOWEST);
    }

    ~ResourceLockDiagnostics()
    {
        _stop.store(true, std::memory_order_release);
        if (_worker.joinable())
            _worker.join();
    }

    uint64_t BeginReader(uint32_t slot, uint64_t frame, uint32_t resource, uint32_t heldReaders,
                         uint32_t writerWaiters)
    {
        const auto sequence = Record(EventKind::ReadBegin, frame, slot, static_cast<uint32_t>(Operation::GetResource),
                                     resource, heldReaders, writerWaiters);

        if (heldReaders == 0)
            return sequence;

        auto& pending = _pendingReads[slot];
        uint64_t expected = 0;
        if (!pending.state.compare_exchange_strong(expected, ReservedSequence, std::memory_order_acq_rel))
        {
            Record(EventKind::PendingReadCollision, frame, slot, static_cast<uint32_t>(Operation::GetResource),
                   resource, heldReaders, writerWaiters, 0, sequence);
            _dumpMask.fetch_or(1u << slot, std::memory_order_release);
            return sequence;
        }

        const auto now = GetTickCount64();
        pending.startedMs.store(now, std::memory_order_relaxed);
        pending.candidateSinceMs.store(0, std::memory_order_relaxed);
        pending.reportedTicketPlusOne.store(0, std::memory_order_relaxed);
        pending.threadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
        pending.frame.store(frame, std::memory_order_relaxed);
        pending.resource.store(resource, std::memory_order_relaxed);
        pending.heldReaders.store(heldReaders, std::memory_order_relaxed);
        pending.state.store(sequence + 1, std::memory_order_release);

        const auto currentWriterWaiters = _writerWaiters[slot].load(std::memory_order_acquire);
        if (currentWriterWaiters > 0)
            MarkOverlap(slot, sequence + 1, currentWriterWaiters);

        return sequence;
    }

    void CompleteReader(uint32_t slot, uint64_t frame, uint32_t resource, uint32_t heldReaders,
                        uint32_t writerWaiters, uint64_t sequence, uint64_t waitMs)
    {
        bool tracked = false;
        bool overlapped = false;
        uint64_t candidateSince = 0;

        if (heldReaders > 0)
        {
            auto& pending = _pendingReads[slot];
            const auto ticket = sequence + 1;
            auto state = pending.state.load(std::memory_order_acquire);

            if (state != 0 && state != ReservedSequence && (state & TicketMask) == ticket)
            {
                // Catch the brief race where a reader acquires before the writer thread
                // publishes its WriterBegin event. This is a resolved overlap, not a stall.
                if ((state & OverlapFlag) == 0 && writerWaiters > 0)
                {
                    MarkOverlap(slot, ticket, writerWaiters);
                    state = pending.state.load(std::memory_order_acquire);
                }

                while (state != 0 && state != ReservedSequence && (state & TicketMask) == ticket)
                {
                    if (pending.state.compare_exchange_weak(state, 0, std::memory_order_acq_rel))
                    {
                        tracked = true;
                        overlapped = (state & OverlapFlag) != 0;
                        candidateSince = pending.candidateSinceMs.load(std::memory_order_relaxed);
                        break;
                    }
                }
            }
        }

        Record(EventKind::ReadAcquired, frame, slot, static_cast<uint32_t>(Operation::GetResource), resource,
               heldReaders, writerWaiters, waitMs, sequence);

        if (tracked && overlapped)
        {
            const auto now = GetTickCount64();
            Record(EventKind::OverlapResolved, frame, slot, static_cast<uint32_t>(Operation::GetResource), resource,
                   heldReaders, writerWaiters, now >= candidateSince ? now - candidateSince : 0, sequence);
            _resolvedCount.fetch_add(1, std::memory_order_relaxed);
            _dumpMask.fetch_or(1u << slot, std::memory_order_release);
        }
    }

    uint64_t BeginBatchRead(uint32_t slot, uint64_t frame, uint32_t writerWaiters)
    {
        return Record(EventKind::BatchReadBegin, frame, slot,
                      static_cast<uint32_t>(Operation::GetReprojectionResources), UINT32_MAX, 0, writerWaiters);
    }

    void CompleteBatchRead(uint32_t slot, uint64_t frame, uint32_t writerWaiters, uint64_t sequence, uint64_t waitMs)
    {
        Record(EventKind::BatchReadAcquired, frame, slot,
               static_cast<uint32_t>(Operation::GetReprojectionResources), UINT32_MAX, 0, writerWaiters, waitMs,
               sequence);
    }

    void WriterBegin(uint32_t slot, uint64_t frame, ResourceLockWriterKind writer, uint32_t writerWaiters)
    {
        const auto operation = WriterOperation(writer);
        Record(EventKind::WriterBegin, frame, slot, operation, UINT32_MAX, 0, writerWaiters);

        const auto state = _pendingReads[slot].state.load(std::memory_order_acquire);
        if (state != 0 && state != ReservedSequence && (state & OverlapFlag) == 0)
            MarkOverlap(slot, state, writerWaiters);
    }

    void WriterAcquired(uint32_t slot, uint64_t frame, ResourceLockWriterKind writer, uint32_t writerWaiters,
                        uint64_t waitMs)
    {
        Record(EventKind::WriterAcquired, frame, slot, WriterOperation(writer), UINT32_MAX, 0, writerWaiters,
               waitMs);
    }

    void PresentExit(uint32_t slot, uint64_t frame)
    {
        Record(EventKind::PresentExit, frame, slot, static_cast<uint32_t>(Operation::GetResource), UINT32_MAX, 0,
               _writerWaiters[slot].load(std::memory_order_acquire));
    }
};


IFGFeature_Dx12::IFGFeature_Dx12()
{
    wchar_t value[2] {};
    const auto length = GetEnvironmentVariableW(L"OPTISCALER_REPROJECTION_LOCK_DIAGNOSTICS", value, 2);
    if (length == 1 && value[0] == L'1')
        _resourceLockDiagnostics = std::make_unique<ResourceLockDiagnostics>(_resourceWriterWaiters, this);
}

IFGFeature_Dx12::~IFGFeature_Dx12() = default;

uint64_t IFGFeature_Dx12::BeginResourceWriterWait(int index, ResourceLockWriterKind writer)
{
    const auto waitStartMs = GetTickCount64();
    const auto writerWaiters =
        _resourceWriterWaiters[index].fetch_add(1, std::memory_order_acq_rel) + 1;

    if (_resourceLockDiagnostics)
        _resourceLockDiagnostics->WriterBegin(index, _frameCount, writer, writerWaiters);

    return waitStartMs;
}

void IFGFeature_Dx12::EndResourceWriterWait(int index, ResourceLockWriterKind writer, uint64_t waitStartMs)
{
    const auto waitMs = GetTickCount64() - waitStartMs;
    const auto remainingWaiters =
        _resourceWriterWaiters[index].fetch_sub(1, std::memory_order_acq_rel) - 1;

    if (_resourceLockDiagnostics)
        _resourceLockDiagnostics->WriterAcquired(index, _frameCount, writer, remainingWaiters, waitMs);

    if (waitMs >= 5)
        LOG_WARN("[FGResourceLock] exclusive resource lock waited {} ms thread={} slot={} writer={}", waitMs,
                 GetCurrentThreadId(), index, static_cast<uint32_t>(writer));
}

void IFGFeature_Dx12::RecordReprojectionPresentExit(int index)
{
    if (_resourceLockDiagnostics)
        _resourceLockDiagnostics->PresentExit(index, _frameCount);
}

ID3D12CommandQueue* IFGFeature_Dx12::GetCommandQueue() { return _gameCommandQueue; }

bool IFGFeature_Dx12::HasResource(FG_ResourceType type, int index)
{
    if (index < 0)
        index = GetIndex();

    return _frameResources[index].contains(type);
}

bool IFGFeature_Dx12::WaitForUIAllocator(UINT index)
{
    return WaitForFenceValue(_uiFence, _uiFenceEvent, _uiAllocatorFenceValues[index]);
}

bool IFGFeature_Dx12::WaitForFenceValue(ID3D12Fence* fence, HANDLE event, UINT64 value)
{
    if (fence == nullptr || event == nullptr || value == 0)
        return true;

    const auto completedValue = fence->GetCompletedValue();
    if (completedValue >= value)
        return true;

    auto result = fence->SetEventOnCompletion(value, event);
    if (FAILED(result))
    {
        LOG_ERROR("Fence SetEventOnCompletion failed. fence {}, completed {}, result {:X}", value, completedValue,
                  (UINT) result);
        return false;
    }

    const auto waitStarted = GetTickCount64();
    const auto waitResult = WaitForSingleObject(event, 5000);
    const auto elapsedMs = GetTickCount64() - waitStarted;
    const auto completedAfterWait = fence->GetCompletedValue();
    if (elapsedMs >= 50)
        LOG_WARN("[D3D12Fence] wait took {} ms fence={:X} target={} completed={}", elapsedMs, (size_t) fence, value,
                 completedAfterWait);
    if (waitResult != WAIT_OBJECT_0)
    {
        LOG_ERROR("Fence wait failed. fence {}, completed {}, waitResult {:X}", value, completedAfterWait, waitResult);
        return false;
    }

    return true;
}

UINT64 IFGFeature_Dx12::SignalSCFence()
{
    std::scoped_lock lock(_scFenceMutex);

    if (_scFence == nullptr || _gameCommandQueue == nullptr)
        return 0;

    // Values must reach the queue in order
    const auto value = ++_scFenceValue;
    auto result = _gameCommandQueue->Signal(_scFence, value);

    if (FAILED(result))
    {
        LOG_ERROR("SC fence signal failed. fence {}, result {:X}", value, (UINT) result);
        return 0;
    }

    return value;
}

void IFGFeature_Dx12::SubmitSCCommandList(UINT index)
{
    if (index >= BUFFER_COUNT || !_scCommandListResetted[index])
        return;

    LOG_DEBUG("Executing _scCommandList[{}]: {:X}", index, (size_t) _scCommandList[index]);
    const auto closeResult = _scCommandList[index]->Close();

    if (closeResult == S_OK)
    {
        _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_scCommandList[index]);
        _scAllocatorFenceValues[index] = SignalSCFence();
    }
    else
    {
        LOG_ERROR("_scCommandList[{}]->Close() error: {:X}", index, (UINT) closeResult);
    }

    _scCommandListResetted[index] = false;
}

bool IFGFeature_Dx12::SubmitUICommandList(UINT index)
{
    if (index >= BUFFER_COUNT || !_uiCommandListResetted[index])
        return true;

    if (_gameCommandQueue == nullptr || _uiFence == nullptr)
    {
        LOG_ERROR("Can't submit UI command list. slot {}, queue {:X}, fence {:X}", index, (size_t) _gameCommandQueue,
                  (size_t) _uiFence);
        return false;
    }

    LOG_DEBUG("Executing _uiCommandList[{}]: {:X}, fence {}", index, (size_t) _uiCommandList[index],
              _uiAllocatorFenceValues[index]);

    auto closeResult = _uiCommandList[index]->Close();
    if (FAILED(closeResult))
    {
        LOG_ERROR("_uiCommandList[{}]->Close() error: {:X}", index, (UINT) closeResult);
        return false;
    }

    _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_uiCommandList[index]);
    _uiCommandListResetted[index] = false;

    auto signalResult = _gameCommandQueue->Signal(_uiFence, _uiAllocatorFenceValues[index]);
    if (FAILED(signalResult))
    {
        LOG_ERROR("UI allocator fence signal failed. slot {}, fence {}, result {:X}", index,
                  _uiAllocatorFenceValues[index], (UINT) signalResult);
        return false;
    }

    return true;
}

ID3D12GraphicsCommandList* IFGFeature_Dx12::GetUICommandList(int index)
{
    if (index < 0 || index >= BUFFER_COUNT)
        index = GetIndex();

    LOG_DEBUG("index: {}", index);

    if (_uiCommandAllocator[0] == nullptr)
    {
        if (_device != nullptr)
            CreateObjects(_device);
        else if (State::Instance().currentD3D12Device != nullptr)
            CreateObjects(State::Instance().currentD3D12Device);
        else
            return nullptr;
    }

    for (size_t j = 0; j < 2; j++)
    {
        auto i = (index + j) % BUFFER_COUNT;

        if (i != index && _uiCommandListResetted[i])
        {
            if (!SubmitUICommandList((UINT) i))
                return nullptr;
        }
    }

    if (!_uiCommandListResetted[index])
    {
        if (!WaitForUIAllocator((UINT) index))
            return nullptr;

        auto result = _uiCommandAllocator[index]->Reset();

        if (result == S_OK)
        {
            result = _uiCommandList[index]->Reset(_uiCommandAllocator[index], nullptr);

            if (result == S_OK)
            {
                _uiCommandListResetted[index] = true;
                _uiAllocatorFenceValues[index] = ++_uiFenceValue;
            }
            else
            {
                LOG_ERROR("_uiCommandList[{}]->Reset() error: {:X}", index, (UINT) result);
                return nullptr;
            }
        }
        else
        {
            LOG_ERROR("_uiCommandAllocator[{}]->Reset() error: {:X}", index, (UINT) result);
            return nullptr;
        }
    }

    return _uiCommandList[index];
}

void IFGFeature_Dx12::ReleaseFences()
{
    std::scoped_lock lock(_scFenceMutex);

    // Recreated with the objects, so they are never signaled from another device's queue
    DeferredRelease::Release(_uiFence);
    DeferredRelease::Release(_scFence);

    for (auto event : { &_uiFenceEvent, &_scFenceEvent })
    {
        if (*event != nullptr)
        {
            DeferredRelease::Enqueue([handle = *event]() { CloseHandle(handle); });
            *event = nullptr;
        }
    }

    _uiFenceValue = 0;
    _scFenceValue = 0;
    memset(_uiAllocatorFenceValues, 0, sizeof(_uiAllocatorFenceValues));
    memset(_scAllocatorFenceValues, 0, sizeof(_scAllocatorFenceValues));
}

ID3D12GraphicsCommandList* IFGFeature_Dx12::GetSCCommandList(int index)
{
    if (index < 0)
        index = GetIndex();

    LOG_DEBUG("index: {}", index);

    if (_scCommandAllocator[0] == nullptr)
    {
        if (_device != nullptr)
            CreateObjects(_device);
        else if (State::Instance().currentD3D12Device != nullptr)
            CreateObjects(State::Instance().currentD3D12Device);
        else
            return nullptr;
    }

    for (size_t j = 0; j < 2; j++)
    {
        auto i = (index + j) % BUFFER_COUNT;

        if (i != index && _scCommandListResetted[i])
        {
            LOG_DEBUG("Executing _scCommandList[{}]: {:X}", i, (size_t) _scCommandList[i]);
            auto closeResult = _scCommandList[i]->Close();

            if (closeResult != S_OK)
                LOG_ERROR("_scCommandList[{}]->Close() error: {:X}", i, (UINT) closeResult);

            _scCommandListResetted[i] = false;
        }
    }

    if (!_scCommandListResetted[index])
    {
        // Keeps the old behavior when the wait fails, callers can't handle a null list
        WaitForFenceValue(_scFence, _scFenceEvent, _scAllocatorFenceValues[index]);

        auto result = _scCommandAllocator[index]->Reset();

        if (result == S_OK)
        {
            result = _scCommandList[index]->Reset(_scCommandAllocator[index], nullptr);

            if (result == S_OK)
                _scCommandListResetted[index] = true;
            else
                LOG_ERROR("_scCommandList[{}]->Reset() error: {:X}", index, (UINT) result);
        }
        else
        {
            LOG_ERROR("_scCommandAllocator[{}]->Reset() error: {:X}", index, (UINT) result);
        }
    }

    return _scCommandList[index];
}

LockedDx12Resource IFGFeature_Dx12::GetResource(FG_ResourceType type, int index, bool traceLockOrder,
                                                                          uint32_t callerHeldSharedLocks)
{
    if (index < 0)
        index = GetIndex();

    const auto writerWaitersBefore = _resourceWriterWaiters[index].load(std::memory_order_acquire);
    if (writerWaitersBefore != 0)
        LOG_WARN("[FGResourceLock] GetResource requested while a writer is waiting thread={} slot={} type={} frame={}",
                 GetCurrentThreadId(), index, (int) type, _frameCount);

    const auto readSequence =
        (_resourceLockDiagnostics && traceLockOrder)
            ? _resourceLockDiagnostics->BeginReader(index, _frameCount, static_cast<uint32_t>(type),
                                                    callerHeldSharedLocks, writerWaitersBefore)
            : UINT64_MAX;

    const auto waitStart = GetTickCount64();
    std::shared_lock lock(_resourceMutex[index]);
    const auto waitMs = GetTickCount64() - waitStart;
    if (waitMs >= 5)
        LOG_WARN("[FGResourceLock] GetResource lock waited {} ms thread={} slot={} type={} frame={}", waitMs,
                 GetCurrentThreadId(), index, (int) type, _frameCount);

    if (_resourceLockDiagnostics && traceLockOrder)
    {
        _resourceLockDiagnostics->CompleteReader(
            index, _frameCount, static_cast<uint32_t>(type), callerHeldSharedLocks,
            _resourceWriterWaiters[index].load(std::memory_order_acquire), readSequence, waitMs);
    }

    auto& resources = _frameResources[index];

    auto it = resources.find(type);
    const bool found = it != resources.end();

    if (found)
        return { &it->second, std::move(lock) };

    return { nullptr, std::move(lock) };
}

LockedReprojectionResources IFGFeature_Dx12::GetReprojectionResources(int index, bool traceLockOrder)
{
    if (index < 0)
        index = GetIndex();

    const auto writerWaitersBefore = _resourceWriterWaiters[index].load(std::memory_order_acquire);
    if (writerWaitersBefore != 0)
        LOG_WARN("[FGResourceLock] reprojection resource read requested while a writer is waiting "
                 "thread={} slot={} frame={}",
                 GetCurrentThreadId(), index, _frameCount);

    const auto readSequence =
        (_resourceLockDiagnostics && traceLockOrder)
            ? _resourceLockDiagnostics->BeginBatchRead(index, _frameCount, writerWaitersBefore)
            : UINT64_MAX;

    const auto waitStart = GetTickCount64();
    LockedReprojectionResources result;
    result.lock = std::shared_lock(_resourceMutex[index]);
    const auto waitMs = GetTickCount64() - waitStart;
    if (waitMs >= 5)
        LOG_WARN("[FGResourceLock] reprojection resource read lock waited {} ms thread={} slot={} frame={}", waitMs,
                 GetCurrentThreadId(), index, _frameCount);

    if (_resourceLockDiagnostics && traceLockOrder)
    {
        _resourceLockDiagnostics->CompleteBatchRead(
            index, _frameCount, _resourceWriterWaiters[index].load(std::memory_order_acquire), readSequence, waitMs);
    }

    auto& resources = _frameResources[index];
    const auto findResource = [&resources](FG_ResourceType type) -> Dx12Resource*
    {
        auto it = resources.find(type);
        return it == resources.end() ? nullptr : &it->second;
    };

    result.hudlessColor = findResource(FG_ResourceType::HudlessColor);
    result.depth = findResource(FG_ResourceType::Depth);
    result.velocity = findResource(FG_ResourceType::Velocity);

    return result;
}

void IFGFeature_Dx12::NewFrame()
{
    if (_waitingNewFrameData)
    {
        LOG_DEBUG("Re-activating FG");
        UpdateTarget();
        Activate();
        _waitingNewFrameData = false;
    }

    auto fIndex = GetIndex();

    // Submit fence value before the slot can be reused
    if (_uiCommandListResetted[fIndex] && !SubmitUICommandList((UINT) fIndex))
        LOG_ERROR("Failed to submit pending UI command list for recycled slot {}", fIndex);

    const auto waitStartMs = BeginResourceWriterWait(fIndex, ResourceLockWriterKind::NewFrame);
    std::unique_lock<std::shared_mutex> lock(_resourceMutex[fIndex]);
    EndResourceWriterWait(fIndex, ResourceLockWriterKind::NewFrame, waitStartMs);

    LOG_DEBUG("_frameCount: {}, fIndex: {}", _frameCount, fIndex);

    _frameResources[fIndex].clear();
    _lastFGFramePresentId = _fgFramePresentId;
}

void IFGFeature_Dx12::ReleaseResourceCopies()
{
    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        const auto waitStartMs = BeginResourceWriterWait(i, ResourceLockWriterKind::ReleaseResourceCopies);
        std::unique_lock<std::shared_mutex> lock(_resourceMutex[i]);
        EndResourceWriterWait(i, ResourceLockWriterKind::ReleaseResourceCopies, waitStartMs);

        bool released = false;

        // Entries are kept, callbacks without the lock index the map
        for (auto& [type, copy] : _resourceCopy[i])
        {
            if (copy == nullptr)
                continue;

            DeferredRelease::Release(copy);
            released = true;
        }

        // Frame resources can point at the released copies
        if (released)
            _frameResources[i].clear();
    }

    _mvFlip.reset();
    _depthFlip.reset();
    _hudlessFlip.reset();

    Hudfix_Dx12::ReleaseBuffers();
}

void IFGFeature_Dx12::ForgetDevice()
{
    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        const auto waitStartMs = BeginResourceWriterWait(i, ResourceLockWriterKind::ForgetDevice);
        std::unique_lock<std::shared_mutex> lock(_resourceMutex[i]);
        EndResourceWriterWait(i, ResourceLockWriterKind::ForgetDevice, waitStartMs);
        _frameResources[i].clear();
    }

    _device = nullptr;
}

bool IFGFeature_Dx12::WillFlip(const Dx12Resource* resource) const
{
    if (State::Instance().activeFgInput != FGInput::Upscaler)
        return false;

    if (resource->type == FG_ResourceType::HudlessColor)
        return resource->flip || Config::Instance()->FGHudlessFlip.value_or_default();

    return Config::Instance()->FGResourceFlip.value_or_default() &&
           (resource->type == FG_ResourceType::Velocity || resource->type == FG_ResourceType::Depth);
}

// UAV format keeping the hudless values, the shader encodes sRGB inputs
static DXGI_FORMAT HudlessFlipFormat(ID3D12Device* device, DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
        break;

    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
        break;

    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        format = DXGI_FORMAT_R10G10B10A2_UNORM;
        break;

    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        break;

    default:
        break;
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT support { format };
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
        (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0)
    {
        return format;
    }

    // Typed UAV stores always work with it
    return DXGI_FORMAT_R8G8B8A8_UNORM;
}

void IFGFeature_Dx12::FlipResource(Dx12Resource* resource, int fIndex)
{
    auto type = resource->type;
    const bool color = type == FG_ResourceType::HudlessColor;

    if (type != FG_ResourceType::Depth && type != FG_ResourceType::Velocity && !color)
        return;

    ID3D12Resource* flipOutput = nullptr;
    std::unique_ptr<RF_Dx12>* flip = nullptr;

    flipOutput = _resourceCopy[fIndex][type];

    const auto format = color ? HudlessFlipFormat(_device, resource->resource->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;

    if (!CreateBufferResource(_device, resource->resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &flipOutput, true,
                              resource->type == FG_ResourceType::Depth, format))
    {
        LOG_ERROR("{}, CreateBufferResource for flip is failed!", magic_enum::enum_name(type));
        return;
    }

    _resourceCopy[fIndex][type] = flipOutput;

    if (type == FG_ResourceType::Depth)
    {
        if (_depthFlip.get() == nullptr)
        {
            _depthFlip = std::make_unique<RF_Dx12>("DepthFlip", _device);
            return;
        }

        flip = &_depthFlip;
    }
    else if (color)
    {
        if (_hudlessFlip.get() == nullptr)
        {
            _hudlessFlip = std::make_unique<RF_Dx12>("HudlessFlip", _device);
            return;
        }

        flip = &_hudlessFlip;
    }
    else
    {
        if (_mvFlip.get() == nullptr)
        {
            _mvFlip = std::make_unique<RF_Dx12>("VelocityFlip", _device);
            return;
        }

        flip = &_mvFlip;
    }

    if (flip->get()->IsInit())
    {
        // Hudless captures come from the game's list mid recording, the shader's state can't be set there
        auto cmdList = (resource->cmdList != nullptr && !color) ? resource->cmdList : GetUICommandList(fIndex);
        if (cmdList == nullptr)
        {
            LOG_ERROR("Can't flip {}: GetUICommandList({}) failed", magic_enum::enum_name(type), fIndex);
            return;
        }

        // Hudless can come in any state
        const auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const bool transition = color && (resource->state & readState) == 0;

        if (transition)
            ResourceBarrier((ID3D12GraphicsCommandList*) cmdList, resource->resource, resource->state, readState);

        auto result = flip->get()->Dispatch((ID3D12GraphicsCommandList*) cmdList, resource->resource, flipOutput,
                                            resource->width, resource->height, true, color);

        if (transition)
            ResourceBarrier((ID3D12GraphicsCommandList*) cmdList, resource->resource, readState, resource->state);

        if (result)
        {
            resource->validity = FG_ResourceValidity::UntilPresent;
            resource->copy = flipOutput;
            resource->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

            // Later work on it has to follow the flip on the UI list
            if (color)
                resource->cmdList = nullptr;
        }
    }
}

bool IFGFeature_Dx12::CreateBufferResourceWithSize(ID3D12Device* device, ID3D12Resource* source,
                                                   D3D12_RESOURCE_STATES state, ID3D12Resource** target, UINT width,
                                                   UINT height, bool UAV, bool depth)
{
    if (device == nullptr || source == nullptr)
        return false;

    auto inDesc = source->GetDesc();

    if (UAV)
        inDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (depth)
        inDesc.Format = DXGI_FORMAT_R32_FLOAT;

    if (*target != nullptr)
    {
        auto bufDesc = (*target)->GetDesc();

        if (bufDesc.Width != width || bufDesc.Height != height || bufDesc.Format != inDesc.Format ||
            bufDesc.Flags != inDesc.Flags)
        {
            // Previous frames can still be using it
            DeferredRelease::Release(*target);
        }
        else
        {
            return true;
        }
    }

    D3D12_HEAP_PROPERTIES heapProperties;
    D3D12_HEAP_FLAGS heapFlags;
    HRESULT hr = source->GetHeapProperties(&heapProperties, &heapFlags);

    if (hr != S_OK)
    {
        LOG_ERROR("GetHeapProperties result: {:X}", (UINT64) hr);
        return false;
    }

    inDesc.Width = width;
    inDesc.Height = height;

    hr = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &inDesc, state, nullptr,
                                         IID_PPV_ARGS(target));

    if (hr != S_OK)
    {
        LOG_ERROR("CreateCommittedResource result: {:X}", (UINT64) hr);
        return false;
    }

    LOG_DEBUG("Created new one: {}x{}", inDesc.Width, inDesc.Height);

    return true;
}

bool IFGFeature_Dx12::CreateBufferResource(ID3D12Device* device, ID3D12Resource* source,
                                           D3D12_RESOURCE_STATES initialState, ID3D12Resource** target, bool UAV,
                                           bool depth, DXGI_FORMAT format)
{
    if (device == nullptr || source == nullptr)
        return false;

    auto inDesc = source->GetDesc();

    if (UAV)
        inDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (depth)
        inDesc.Format = DXGI_FORMAT_R32_FLOAT;
    else if (format != DXGI_FORMAT_UNKNOWN)
        inDesc.Format = format;

    if (*target != nullptr)
    {
        auto bufDesc = (*target)->GetDesc();

        if (bufDesc.Width != inDesc.Width || bufDesc.Height != inDesc.Height || bufDesc.Format != inDesc.Format ||
            bufDesc.Flags != inDesc.Flags)
        {
            // Previous frames can still be using it
            DeferredRelease::Release(*target);
        }
        else
        {
            return true;
        }
    }

    D3D12_HEAP_PROPERTIES heapProperties;
    D3D12_HEAP_FLAGS heapFlags;
    auto hr = source->GetHeapProperties(&heapProperties, &heapFlags);

    hr = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &inDesc, initialState, nullptr,
                                         IID_PPV_ARGS(target));

    if (hr != S_OK)
    {
        LOG_ERROR("CreateCommittedResource result: {:X}", (UINT64) hr);
        return false;
    }

    LOG_DEBUG("Created new one: {}x{}", inDesc.Width, inDesc.Height);

    return true;
}

void IFGFeature_Dx12::ResourceBarrier(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* resource,
                                      D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
    if (beforeState == afterState)
        return;

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = beforeState;
    barrier.Transition.StateAfter = afterState;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList->ResourceBarrier(1, &barrier);
}

bool IFGFeature_Dx12::CopyResource(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* source, ID3D12Resource** target,
                                   D3D12_RESOURCE_STATES sourceState)
{
    auto result = true;

    ResourceBarrier(cmdList, source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);

    if (CreateBufferResource(_device, source, D3D12_RESOURCE_STATE_COPY_DEST, target))
        cmdList->CopyResource(*target, source);
    else
        result = false;

    ResourceBarrier(cmdList, source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);

    return result;
}

// DXGI rejects (E_INVALIDARG) a resize that adds or removes these, they stay as the swapchain was created. Only for
// Flip Meter, the other outputs recover from a failed reuse by discarding the kept swapchain and creating a new one
// with the game's flags.
static UINT FlagsForSwapchainReuse(IDXGISwapChain* swapchain, UINT flags)
{
    if (State::Instance().activeFgOutput != FGOutput::FlipMeter)
        return flags;
    constexpr UINT immutable = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    DXGI_SWAP_CHAIN_DESC kept {};
    if (swapchain == nullptr || FAILED(swapchain->GetDesc(&kept)))
        return flags;
    if ((flags & immutable) == (kept.Flags & immutable))
        return flags;
    LOG_WARN("Reusing swapchain with flags {:X}, it was created with {:X}, keeping its creation flags", flags,
             kept.Flags);
    return (flags & ~immutable) | (kept.Flags & immutable);
}

bool IFGFeature_Dx12::CreateSwapchain(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, DXGI_SWAP_CHAIN_DESC* desc,
                                      IDXGISwapChain** swapChain, bool readyToRelease)
{
    if (State::Instance().currentFGSwapchain != nullptr && _hwnd == desc->OutputWindow)
    {
        if (Config::Instance()->FGPreserveSwapChain.value_or_default())
        {
            LOG_WARN("FG swapchain already created for the same output window!");
            auto result =
                State::Instance().currentFGSwapchain->ResizeBuffers(
                    desc->BufferCount, desc->BufferDesc.Width, desc->BufferDesc.Height, desc->BufferDesc.Format,
                    FlagsForSwapchainReuse(State::Instance().currentFGSwapchain, desc->Flags)) == S_OK;

            if (!result)
                return false;

            *swapChain = State::Instance().currentFGSwapchain;
            (*swapChain)->AddRef();
            SwapchainReused();

            return true;
        }
        // Game is creating new swapchain without releasing old one,
        // we need to release it to avoid errors
        else if (readyToRelease)
        {
            LOG_INFO("Releasing old swapchain");
            ReleaseSwapchain(_hwnd);
        }
        else
        {
            LOG_WARN("FG swapchain already exists for the same output window and is not ready to release!");
            return false;
        }
    }

    return CreateSwapchainInternal(factory, cmdQueue, desc, swapChain);
}

bool IFGFeature_Dx12::CreateSwapchain1(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                       DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                       IDXGISwapChain1** swapChain, bool readyToRelease)
{
    if (State::Instance().currentFGSwapchain != nullptr && _hwnd == hwnd)
    {
        if (Config::Instance()->FGPreserveSwapChain.value_or_default())
        {
            LOG_WARN("FG swapchain already created for the same output window!");
            auto result = State::Instance().currentFGSwapchain->ResizeBuffers(
                              desc->BufferCount, desc->Width, desc->Height, desc->Format,
                              FlagsForSwapchainReuse(State::Instance().currentFGSwapchain, desc->Flags)) == S_OK;

            if (!result)
                return false;

            *swapChain = (IDXGISwapChain1*) State::Instance().currentFGSwapchain;
            (*swapChain)->AddRef();
            SwapchainReused();

            return true;
        }
        // Game is creating new swapchain without releasing old one,
        // we need to release it to avoid errors
        else if (readyToRelease)
        {
            LOG_INFO("Releasing old swapchain");
            ReleaseSwapchain(_hwnd);
        }
        else
        {
            LOG_WARN("FG swapchain already exists for the same output window and is not ready to release!");
            return false;
        }
    }

    return CreateSwapchain1Internal(factory, cmdQueue, hwnd, desc, pFullscreenDesc, swapChain);
}
