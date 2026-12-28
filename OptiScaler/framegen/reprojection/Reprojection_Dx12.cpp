#include "pch.h"
#include "Reprojection_Dx12.h"
#include "swapchain/reprojectionSwapchain.h"

#include <hudfix/Hudfix_Dx12.h>
#include <shaders/reproject/CameraLatch.h>
#include <low_latency/input/camera_scan.h>
#include <hudfix/Hudfix_Dx11.h>
#include <menu/menu_overlay_dx.h>

#include <misc/DeferredRelease.h>
#include <magic_enum.hpp>

namespace
{
int GetReprojectionResourceState(const Dx12Resource* resource)
{
    return resource ? static_cast<int>(resource->validity) + 1 : 0;
}
} // namespace

void Reprojection_Dx12::ReleaseObjects()
{
    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        DeferredRelease::Release(_uiCommandAllocator[i]);
        DeferredRelease::Release(_uiCommandList[i]);
        DeferredRelease::Release(_scCommandAllocator[i]);
        DeferredRelease::Release(_scCommandList[i]);

        _scCommandListResetted[i] = false;
        _scAllocatorFenceValues[i] = 0;

        _uiCommandListResetted[i] = false;
        _uiAllocatorFenceValues[i] = 0;
    }

    ReleaseFences();

    _cameraGate.reset();
    _renderUI.reset();
    _hudlessCompare.reset();
    _reproject.reset();
    _mvFlip.reset();
    _depthFlip.reset();

    ReleaseResourceCopies();
}

void Reprojection_Dx12::CreateObjects(ID3D12Device* InDevice)
{
    _device = InDevice;

    if (_uiCommandAllocator[0] != nullptr)
        return;

    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        _scCommandListResetted[i] = false;
        _scAllocatorFenceValues[i] = 0;
        _uiCommandListResetted[i] = false;
        _uiAllocatorFenceValues[i] = 0;

        // UI Command List setup
        InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_uiCommandAllocator[i]));
        _uiCommandAllocator[i]->SetName(std::format(L"_uiCommandAllocator[{}]", i).c_str());

        InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _uiCommandAllocator[i], NULL,
                                    IID_PPV_ARGS(&_uiCommandList[i]));
        _uiCommandList[i]->SetName(std::format(L"_uiCommandList[{}]", i).c_str());
        _uiCommandList[i]->Close();

        if (_uiFence == nullptr)
        {
            InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_uiFence));
            _uiFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        }

        // Swapchain Command List setup
        InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_scCommandAllocator[i]));
        _scCommandAllocator[i]->SetName(std::format(L"_scCommandAllocator[{}]", i).c_str());

        InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _scCommandAllocator[i], NULL,
                                    IID_PPV_ARGS(&_scCommandList[i]));
        _scCommandList[i]->SetName(std::format(L"_scCommandList[{}]", i).c_str());
        _scCommandList[i]->Close();

        if (_scFence == nullptr)
        {
            InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_scFence));
            _scFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        }
    }
}

bool Reprojection_Dx12::CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue,
                                                DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain)
{
    IDXGISwapChain* realSwapchain {};
    auto result = factory->CreateSwapChain(cmdQueue, desc, &realSwapchain);

    if (SUCCEEDED(result) && swapChain)
    {
        auto reprojectionSwapchain =
            new ReprojectionDXGISwapChain(realSwapchain, cmdQueue, desc->OutputWindow, 0, false);

        *swapChain = reprojectionSwapchain;

        _gameCommandQueue = cmdQueue;
        _swapChain = *swapChain;
        _hwnd = desc->OutputWindow;
        return true;
    }
    return false;
}

bool Reprojection_Dx12::CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                                 DXGI_SWAP_CHAIN_DESC1* desc,
                                                 DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                                 IDXGISwapChain1** swapChain)
{
    IDXGIFactory2* factory2 = nullptr;
    if (factory->QueryInterface(IID_PPV_ARGS(&factory2)) != S_OK)
        return false;

    IDXGISwapChain1* realSwapchain1 {};

    auto result = factory2->CreateSwapChainForHwnd(cmdQueue, hwnd, desc, pFullscreenDesc, nullptr, &realSwapchain1);
    factory2->Release();

    if (SUCCEEDED(result) && swapChain)
    {
        auto reprojectionSwapchain1 = new ReprojectionDXGISwapChain(realSwapchain1, cmdQueue, hwnd, 0, false);

        *swapChain = reprojectionSwapchain1;

        _gameCommandQueue = cmdQueue;
        _swapChain = *swapChain;
        _hwnd = hwnd;
        return true;
    }
    return false;
}

bool Reprojection_Dx12::ReleaseSwapchain(HWND hwnd)
{
    if (hwnd != _hwnd || _hwnd == NULL)
        return false;

    CameraLatch::getInstance().cancelWaits();
    MenuOverlayDx::CleanupRenderTarget(true, NULL);
    ReleaseObjects();

    ForgetDevice();

    return true;
}

void Reprojection_Dx12::CreateContext(ID3D12Device* device, FG_Constants& fgConstants)
{
    if (_device != nullptr)
        return;

    _device = device;
    CreateObjects(device);
}

void Reprojection_Dx12::Activate()
{
    if (!_isActive)
    {
        UpdateTarget();
        _isActive = true;
    }
}

void Reprojection_Dx12::Deactivate() { _isActive = false; }

void Reprojection_Dx12::DestroyFGContext()
{
    Deactivate();
    ReleaseObjects();
}

bool Reprojection_Dx12::Shutdown()
{
    CameraLatch::getInstance().cancelWaits();
    MenuOverlayDx::CleanupRenderTarget(true, NULL);
    DestroyFGContext();
    return true;
}

void Reprojection_Dx12::EvaluateState(ID3D12Device* device, FG_Constants& fgConstants)
{
    OwnedLockGuard lock(Mutex, 555);

    if (State::Instance().isShuttingDown)
        return;

    _constants = fgConstants;

    if (Config::Instance()->IsFGEnabled())
    {
        if (_device == nullptr)
            CreateContext(device, fgConstants);

        if (!IsPaused() && !IsActive())
            Activate();
    }
    else
    {
        Deactivate();
        ReleaseResourceCopies();
        _cameraGate.reset();
        _reproject.reset();
    }

    if (State::Instance().fgChanged)
    {
        LOG_DEBUG("FGchanged");

        State::Instance().fgChanged = false;

        Hudfix_Dx12::ResetCounters();
        Hudfix_Dx11::ResetCounters();

        // Pause for 10 frames
        UpdateTarget();

        // Release FG mutex
        if (Mutex.getOwner() == 2)
            Mutex.unlockThis(2);
    }
}

std::optional<double> Reprojection_Dx12::ReadGpuTime(void* commandQueue)
{
    // In the future we might not be able to use this provided commandQueue
    if (_reproject && _reproject->IsInit() && commandQueue)
    {
        return _reproject->ReadGpuTime((ID3D12CommandQueue*) commandQueue);
    }

    return std::nullopt;
}

bool Reprojection_Dx12::Present()
{
    auto fIndex = GetIndex();
    static const bool verboseTraceEnabled = []()
    {
        wchar_t value[2] {};
        const auto length = GetEnvironmentVariableW(L"OPTISCALER_REPROJECTION_VERBOSE_TRACE", value, 2);
        return length == 1 && value[0] == L'1';
    }();
    const bool traceThisFrame = verboseTraceEnabled && ((_frameCount & 0x3FF) == 0);
    const auto traceStage = [&](const char* stage)
    {
        if (traceThisFrame)
            LOG_TRACE("[Reprojection] frame={} slot={} stage={}", _frameCount, fIndex, stage);
    };

    traceStage("present.enter");

    traceStage("mouse-delta.read.begin");
    auto mouseDeltaSinceSim = InputCollection::getInstance().readDeltaSinceSim(_frameCount);
    traceStage("mouse-delta.read.end");
    if (traceThisFrame)
        LOG_TRACE("mouseDeltaSinceSim: x:{}, y:{}", mouseDeltaSinceSim.x, mouseDeltaSinceSim.y);

    traceStage("sim-timestamp.begin");
    _timeSinceSimStart = Util::GetTimestamp() - mouseDeltaSinceSim.startTimestampNs;
    traceStage("sim-timestamp.end");

    traceStage("active-state.begin");
    _reprojectionActive = IsActive();
    traceStage("active-state.end");
    traceStage("present.state-read");

    // 1. Dispatch custom UI and Hudless shaders
    if (Config::Instance()->FGDrawUIOverFG.value_or_default())
    {
        traceStage("ui.begin");
        auto ui = GetResource(FG_ResourceType::UIColor, fIndex);
        traceStage("ui.resource-read");
        if (ui && (ui->validity != FG_ResourceValidity::ValidNow))
        {
            if (_renderUI.get() == nullptr ||
                Config::Instance()->FGUIPremultipliedAlpha.value_or_default() != _renderUI->IsPreMultipliedAlpha())
            {
                traceStage("ui.renderer-create.begin");
                _renderUI = std::make_unique<RUI_Dx12>("RenderUI", _device,
                                                       Config::Instance()->FGUIPremultipliedAlpha.value_or_default());
                traceStage("ui.renderer-create.end");
            }
            else if (_renderUI->IsInit())
            {
                traceStage("ui.command-list.begin");
                auto commandList = GetSCCommandList(fIndex);
                traceStage("ui.command-list.end");
                _renderUI->Dispatch((IDXGISwapChain3*) _swapChain, commandList, ui->GetResource(), ui->state);
                traceStage("ui.dispatch.end");
            }
        }
        traceStage("ui.end");
    }

    if (IsActive() && !IsPaused())
    {
        traceStage("resources.begin");

        static const bool useSingleResourceLock = []()
        {
            wchar_t value[2] {};
            const auto length = GetEnvironmentVariableW(L"OPTISCALER_REPROJECTION_SINGLE_RESOURCE_LOCK", value, 2);
            return length == 1 && value[0] == L'1';
        }();

        LockedReprojectionResources lockedResources;
        LockedDx12Resource hudlessLock;
        LockedDx12Resource depthLock;
        LockedDx12Resource velocityLock;
        Dx12Resource* hudless = nullptr;
        Dx12Resource* depth = nullptr;
        Dx12Resource* velocity = nullptr;

        if (useSingleResourceLock)
        {
            traceStage("resources.single-lock.begin");
            lockedResources = GetReprojectionResources(fIndex, true);
            hudless = lockedResources.hudlessColor;
            depth = lockedResources.depth;
            velocity = lockedResources.velocity;
            traceStage("resources.single-lock.end");
        }
        else
        {
            uint32_t heldSharedResourceLocks = 0;

            traceStage("resource.hudless.get.begin");
            hudlessLock = GetResource(FG_ResourceType::HudlessColor, fIndex, true, heldSharedResourceLocks);
            hudless = hudlessLock.resource;
            if (hudlessLock.lock.owns_lock())
                ++heldSharedResourceLocks;
            traceStage("resource.hudless.get.end");

            traceStage("resource.depth.get.begin");
            depthLock = GetResource(FG_ResourceType::Depth, fIndex, true, heldSharedResourceLocks);
            depth = depthLock.resource;
            if (depthLock.lock.owns_lock())
                ++heldSharedResourceLocks;
            traceStage("resource.depth.get.end");

            traceStage("resource.velocity.get.begin");
            velocityLock = GetResource(FG_ResourceType::Velocity, fIndex, true, heldSharedResourceLocks);
            velocity = velocityLock.resource;
            traceStage("resource.velocity.get.end");
        }

        traceStage("resources.end");
        const int resourceStateCode = GetReprojectionResourceState(hudless) |
                                      (GetReprojectionResourceState(depth) << 3) |
                                      (GetReprojectionResourceState(velocity) << 6);
        static std::atomic<int> previousResourceState { -1 };
        const int oldResourceState = previousResourceState.exchange(resourceStateCode, std::memory_order_relaxed);
        if (resourceStateCode != oldResourceState)
            LOG_DEBUG("[Reprojection] resource state changed frame={} slot={} lockMode={} "
                      "hudless={} depth={} velocity={}",
                      _frameCount, fIndex, useSingleResourceLock ? "single" : "legacy", GetReprojectionResourceState(hudless),
                      GetReprojectionResourceState(depth), GetReprojectionResourceState(velocity));

        if (hudless && (hudless->validity != FG_ResourceValidity::ValidNow) && depth &&
            (depth->validity != FG_ResourceValidity::ValidNow))
        {
            if (_reproject.get() == nullptr)
            {
                traceStage("reproject.create.begin");
                _reproject = std::make_unique<Reproject_Dx12>("Reproject", _device);
                traceStage("reproject.create.end");
            }
            else if (_reproject->IsInit())
            {
                traceStage("sc-command-list.acquire.begin");
                auto commandList = GetSCCommandList(fIndex);
                traceStage("sc-command-list.acquire.end");

                ReprojectionParams params {};

                // The GPU waits for the camera of the next frame, not this present
                bool cameraHeld = false;
                const bool wantsGameCamera = _reproject->WantsGameCamera();
                if (traceThisFrame)
                    LOG_TRACE("[Reprojection] frame={} slot={} wantsGameCamera={} renderedCameraSeq={} waitMs={}",
                              _frameCount, fIndex, wantsGameCamera, _cameraSeq[fIndex],
                              Reproject::CameraWaitConfigMs());

                if (wantsGameCamera)
                {
                    if (_cameraGate == nullptr)
                    {
                        traceStage("camera-gate.create.begin");
                        _cameraGate = std::make_unique<CameraGate_Dx12>(_device);
                        traceStage("camera-gate.create.end");
                    }

                    traceStage("camera-gate.hold.begin");
                    cameraHeld =
                        _cameraGate->Hold(_gameCommandQueue, _cameraSeq[fIndex], Reproject::CameraWaitConfigMs());
                    if (traceThisFrame)
                        LOG_TRACE("[Reprojection] frame={} slot={} cameraGateHeld={}", _frameCount, fIndex, cameraHeld);
                    traceStage("camera-gate.hold.end");
                }

                FilloutData data {};
                traceStage("fillout-data.begin");
                FilloutReprojectionData(data, fIndex);
                traceStage("fillout-data.end");

                // The warp is set up for the camera the GPU waits for, without it the latch pass leaves the frame as it
                // is
                if (cameraHeld && !camerawait::Newer(data.newestCameraSeq, data.renderedCameraSeq))
                    data.newestCameraSeq = camerawait::Next(data.renderedCameraSeq);
                data.depthWidth = (uint32_t) depth->width;
                data.depthHeight = (uint32_t) depth->height;

                ID3D12Resource* velocityResource = nullptr;
                D3D12_RESOURCE_STATES velocityState = D3D12_RESOURCE_STATE_COMMON;

                if (velocity && velocity->validity != FG_ResourceValidity::ValidNow)
                {
                    velocityResource = velocity->GetResource();
                    velocityState = velocity->state;

                    data.hasMotionVectors = velocityResource != nullptr;
                    data.mvWidth = (uint32_t) velocity->width;
                    data.mvHeight = (uint32_t) velocity->height;

                    // Not every input provides the size
                    if (velocityResource && (data.mvWidth == 0 || data.mvHeight == 0))
                    {
                        auto mvDesc = velocityResource->GetDesc();
                        data.mvWidth = (uint32_t) mvDesc.Width;
                        data.mvHeight = mvDesc.Height;
                    }
                }

                traceStage("reproject.fillout-struct.begin");
                _reproject->FilloutStruct(data, params);
                traceStage("reproject.fillout-struct.end");

                traceStage("camera-scan.begin");
                CameraScan::OnReprojectionFrame(_reproject->WantsGameCamera(), _reproject->NewerCameraReliable());
                traceStage("camera-scan.end");

                traceStage("reproject.dispatch.begin");
                const bool dispatchSucceeded = _reproject->Dispatch(
                    (IDXGISwapChain3*) _swapChain, commandList, params, hudless->GetResource(), hudless->state,
                    depth->GetResource(), depth->state, velocityResource, velocityState);
                if (traceThisFrame)
                    LOG_TRACE("[Reprojection] frame={} slot={} dispatchSucceeded={} bypassed={}", _frameCount, fIndex,
                              dispatchSucceeded, _reproject->IsBypassed());
                traceStage("reproject.dispatch.end");

                _reprojectionActive = !_reproject->IsBypassed();
            }
            else
            {
                traceStage("reproject.not-initialized");
            }
        }
        else
        {
            traceStage("resources.not-ready");
        }
    }
    else
    {
        traceStage("present.inactive-or-paused");
    }

    // 2. Execute the populated command lists
    if (_uiCommandListResetted[fIndex])
    {
        traceStage("ui-submit.begin");
        const auto closeResult = _uiCommandList[fIndex]->Close();
        if (traceThisFrame)
            LOG_TRACE("[Reprojection] frame={} slot={} uiCloseResult={:X}", _frameCount, fIndex,
                      (unsigned int) closeResult);
        if (closeResult == S_OK)
        {
            traceStage("ui-submit.execute.begin");
            _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_uiCommandList[fIndex]);
            traceStage("ui-submit.execute.end");
        }

        traceStage("ui-submit.signal.begin");
        const auto signalResult = _gameCommandQueue->Signal(_uiFence, _uiAllocatorFenceValues[fIndex]);
        if (traceThisFrame)
            LOG_TRACE("[Reprojection] frame={} slot={} uiSignalResult={:X}", _frameCount, fIndex,
                      (unsigned int) signalResult);
        traceStage("ui-submit.signal.end");
        _uiCommandListResetted[fIndex] = false;
    }

    traceStage("sc-submit.begin");
    SubmitSCCommandList(fIndex);
    traceStage("sc-submit.end");

    // Returning false usually means "I didn't present, the caller still needs to call original Present",
    // which aligns with standard pass-through logic if you are purely injecting shaders before Present.
    traceStage("present.exit");
    RecordReprojectionPresentExit(fIndex);
    return false;
}

bool Reprojection_Dx12::SetResource(Dx12Resource* inputResource)
{
    if (inputResource == nullptr || inputResource->resource == nullptr)
        return false;

    auto fIndex = inputResource->frameIndex < 0 ? GetIndex() : inputResource->frameIndex;
    auto& type = inputResource->type;

    const auto waitStartMs = BeginResourceWriterWait(fIndex, ResourceLockWriterKind::SetResource);
    std::unique_lock<std::shared_mutex> lock(_resourceMutex[fIndex]);
    EndResourceWriterWait(fIndex, ResourceLockWriterKind::SetResource, waitStartMs);

    if (type == FG_ResourceType::HudlessColor)
    {
        if (Config::Instance()->FGDisableHudless.value_or_default())
            return false;

        // Making a copy if it's just valid now to be able to use it later
        if (IsActive() && inputResource->validity == FG_ResourceValidity::ValidNow)
            inputResource->validity = FG_ResourceValidity::ValidButMakeCopy;

        if (!_noHudless[fIndex] && (_frameResources[fIndex][type].validity == FG_ResourceValidity::ValidNow))
        {
            return false;
        }

        if (!_noHudless[fIndex] && Config::Instance()->FGOnlyAcceptFirstHudless.value_or_default() &&
            inputResource->validity != FG_ResourceValidity::UntilPresentFromDispatch)
        {
            return false;
        }
    }
    else if (type == FG_ResourceType::Depth || type == FG_ResourceType::Velocity)
    {
        // Making a copy if it's just valid now to be able to use it later
        if (IsActive() && inputResource->validity == FG_ResourceValidity::ValidNow)
            inputResource->validity = FG_ResourceValidity::ValidButMakeCopy;
    }

    auto fResource = &_frameResources[fIndex][type];
    fResource->type = type;
    fResource->state = inputResource->state;
    fResource->validity = inputResource->validity;
    fResource->resource = inputResource->resource;
    fResource->cmdList = inputResource->cmdList;

    fResource->top = inputResource->top;
    fResource->left = inputResource->left;
    fResource->width = inputResource->width;
    fResource->height = inputResource->height;

    // A new resource for the slot, its old copy is stale. A re-tag passes the slot itself
    if (inputResource != fResource)
        fResource->copy = nullptr;

    if (inputResource->cmdList != nullptr && fResource->validity == FG_ResourceValidity::ValidButMakeCopy)
    {
        LOG_DEBUG("Making a resource copy of: {}", magic_enum::enum_name(type));

        ID3D12Resource* copyOutput = nullptr;

        if (_resourceCopy[fIndex].contains(type))
            copyOutput = _resourceCopy[fIndex][type];

        if (!CopyResource(inputResource->cmdList, inputResource->resource, &copyOutput, inputResource->state))
        {
            LOG_ERROR("{}, CopyResource error!", magic_enum::enum_name(type));
            return false;
        }

        _resourceCopy[fIndex][type] = copyOutput;
        _resourceCopy[fIndex][type]->SetName(std::format(L"_resourceCopy[{}][{}]", fIndex, (UINT) type).c_str());
        fResource->copy = copyOutput;
        fResource->state = D3D12_RESOURCE_STATE_COPY_DEST;

        fResource->validity = FG_ResourceValidity::UntilPresent;
    }

    SetResourceReady(type, fIndex);
    return true;
}

void Reprojection_Dx12::SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) { _gameCommandQueue = queue; }

void* Reprojection_Dx12::FrameGenerationContext() { return nullptr; }

void* Reprojection_Dx12::SwapchainContext() { return nullptr; }
