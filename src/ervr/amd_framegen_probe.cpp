#include "amd_framegen_probe.h"
#include "config.h"
#include "dx12_blit.h"
#include "log.h"
#include "reshade_addon.h"
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include "fidelityfx/dx12/ffx_api_dx12.h"
#include "fidelityfx/ffx_framegeneration.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace ervr {
namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT kInitialLogFrames = 8;
constexpr UINT kSampleWidth = 64;
constexpr UINT kSampleBytes = 256;
constexpr UINT kSampleStride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT kTimestampOffset = 4 * kSampleStride;
constexpr UINT kReadbackBytes = kTimestampOffset + 4 * sizeof(uint64_t);
constexpr auto kColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr auto kReadState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

struct Eye {
    ffxContext context{};
    ComPtr<ID3D12Resource> color, output;
};

class Probe {
public:
    bool Left(const Dx12Frame& f);
    void Right(const Dx12Frame& f, bool haveLeft, bool haveRealPair, float fov);
    void Pause();
    void Release();

private:
    bool Initialize(const Dx12Frame& f);
    bool MakeTexture(ID3D12Resource** target, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                     D3D12_RESOURCE_STATES state);
    bool MakeBuffer(ID3D12Resource** target, uint64_t bytes, D3D12_HEAP_TYPE heap,
                    D3D12_RESOURCE_STATES state);
    bool UploadGuide(unsigned eyeIndependentGuide, float depthValue);
    bool Dispatch(Eye& eye, float fov, float delta, bool reset);
    void Sample(ID3D12Resource* texture, UINT slot, D3D12_RESOURCE_STATES state);
    void ReadResult();
    bool Check(ffxReturnCode_t rc, const char* operation);
    bool Accept(const Dx12Frame& f) const;

    HMODULE module_ = nullptr;
    PfnFfxConfigure configure_ = nullptr;
    PfnFfxDispatch dispatch_ = nullptr;
    PfnFfxDestroyContext destroy_ = nullptr;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12QueryHeap> queries_;
    ComPtr<ID3D12Resource> readback_;
    std::array<ComPtr<ID3D12Resource>, 2> guides_, uploads_;
    std::array<Eye, 2> eyes_;
    Dx12Blitter blit_;
    UINT width_ = 0, height_ = 0;
    uint64_t submitted_ = 0;
    uint64_t frequency_ = 0, fenceValue_ = 0, pending_ = 0, lastTick_ = 0;
    uint64_t lastReportTick_ = 0;
    unsigned missed_ = 0;
    bool tried_ = false, ready_ = false, reset_ = true;
};

Probe g_probe;
std::atomic<int> g_override{-1};
std::atomic<uint64_t> g_completed{0};
std::atomic<bool> g_failed{false};

bool Enabled() {
    const int override = g_override.load(std::memory_order_relaxed);
    if (override >= 0) return override != 0;
    static const bool initial = GetPrivateProfileIntW(L"Experimental", L"ReplayAmdFrameGenProbe",
                                                     0, Cfg().iniPath.c_str()) != 0;
    return initial;
}

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
             D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
}

bool Probe::Check(ffxReturnCode_t rc, const char* operation) {
    if (rc == FFX_API_RETURN_OK) return true;
    LOGW("[amd-framegen] %s failed with code %u", operation, (unsigned)rc);
    return false;
}

bool Probe::MakeTexture(ID3D12Resource** target, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                        D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width_; desc.Height = height_; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.Format = format; desc.SampleDesc.Count = 1; desc.Flags = flags;
    return SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                       nullptr, IID_PPV_ARGS(target)));
}

bool Probe::MakeBuffer(ID3D12Resource** target, uint64_t bytes, D3D12_HEAP_TYPE type,
                       D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{type};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes; desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                       nullptr, IID_PPV_ARGS(target)));
}

bool Probe::UploadGuide(unsigned index, float depthValue) {
    const auto desc = guides_[index]->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    uint64_t bytes = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &bytes);
    if (!MakeBuffer(uploads_[index].GetAddressOf(), bytes, D3D12_HEAP_TYPE_UPLOAD,
                    D3D12_RESOURCE_STATE_GENERIC_READ)) return false;
    const D3D12_RANGE none{0, 0};
    void* memory = nullptr;
    if (FAILED(uploads_[index]->Map(0, &none, &memory))) return false;
    memset(memory, 0, size_t(bytes));
    if (index == 0) {
        for (UINT y = 0; y < height_; ++y) {
            auto* row = reinterpret_cast<float*>(static_cast<uint8_t*>(memory) + size_t(y) * layout.Footprint.RowPitch);
            std::fill_n(row, width_, depthValue);
        }
    }
    uploads_[index]->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = uploads_[index].Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = layout;
    dst.pResource = guides_[index].Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(list_.Get(), dst.pResource, D3D12_RESOURCE_STATE_COPY_DEST, kReadState);
    return true;
}

bool Probe::Initialize(const Dx12Frame& f) {
    if (!f.device || !f.queue || !f.backBuffer || f.width < 128 || f.height < 128) return false;
    const auto& ini = Cfg().iniPath;
    const auto dll = ini.substr(0, ini.find_last_of(L"\\/") + 1) + L"amd_fidelityfx_dx12.dll";
    module_ = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module_) {
        LOGW("[amd-framegen] Could not load AMD runtime (Windows error %lu)", GetLastError());
        return false;
    }
    const auto create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module_, "ffxCreateContext"));
    destroy_ = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module_, "ffxDestroyContext"));
    configure_ = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module_, "ffxConfigure"));
    dispatch_ = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module_, "ffxDispatch"));
    if (!create || !destroy_ || !configure_ || !dispatch_) return false;
    device_ = f.device; queue_ = f.queue; width_ = f.width; height_ = f.height;
    D3D12_QUERY_HEAP_DESC query{};
    query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; query.Count = 4;
    if (FAILED(f.queue->GetTimestampFrequency(&frequency_)) || !frequency_ ||
        FAILED(f.device->CreateQueryHeap(&query, IID_PPV_ARGS(&queries_))) ||
        FAILED(f.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))) ||
        FAILED(f.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_))) ||
        FAILED(f.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr, IID_PPV_ARGS(&list_))) ||
        !MakeBuffer(readback_.GetAddressOf(), kReadbackBytes, D3D12_HEAP_TYPE_READBACK,
                    D3D12_RESOURCE_STATE_COPY_DEST) || !blit_.Ensure(f.device)) return false;

    for (auto& eye : eyes_) {
        ffxCreateBackendDX12Desc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = f.device;
        ffxCreateContextDescFrameGeneration setup{};
        setup.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        setup.header.pNext = &backend.header;
        setup.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED | FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
        setup.displaySize = setup.maxRenderSize = {width_, height_};
        setup.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
        if (!Check(create(&eye.context, &setup.header, nullptr), "Create stereo context") ||
            !MakeTexture(eye.color.GetAddressOf(), kColorFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kReadState) ||
            !MakeTexture(eye.output.GetAddressOf(), kColorFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) return false;
    }
    if (!MakeTexture(guides_[0].GetAddressOf(), DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST) ||
        !MakeTexture(guides_[1].GetAddressOf(), DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                     D3D12_RESOURCE_STATE_COPY_DEST) ||
        !UploadGuide(0, 0.025f) || !UploadGuide(1, 0.f) || FAILED(list_->Close())) return false;
    ID3D12CommandList* commands[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, commands);
    if (FAILED(queue_->Signal(fence_.Get(), fenceValue_ + 1))) return false;
    ++fenceValue_;
    LOGI("[amd-framegen] probe started: two %ux%u real eye colors, fixed synthetic depth, zero motion",
         width_, height_);
    return true;
}

bool Probe::Accept(const Dx12Frame& f) const {
    return ready_ && f.device == device_.Get() && f.queue == queue_.Get() &&
           f.width == width_ && f.height == height_;
}

bool Probe::Left(const Dx12Frame& f) {
    if (!Accept(f)) return false;
    ReadResult();
    if (!ready_) return false;
    if (fence_->GetCompletedValue() < fenceValue_) {
        ++missed_;
        reset_ = true;
        return false;
    }
    const bool copied = blit_.Copy(f.queue, f.backBuffer, D3D12_RESOURCE_STATE_PRESENT,
                                   eyes_[0].color.Get(), kReadState);
    if (!copied) reset_ = true;
    return copied;
}

bool Probe::Dispatch(Eye& eye, float fov, float delta, bool reset) {
    ffxConfigureDescFrameGeneration config{};
    config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    config.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    config.frameGenerationEnabled = true;
    config.frameID = submitted_ + 1;
    config.generationRect = {0, 0, int32_t(width_), int32_t(height_)};
    if (!Check(configure_(&eye.context, &config.header), "Configure")) return false;
    ffxDispatchDescFrameGenerationPrepare prepare{};
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
    prepare.commandList = list_.Get();
    prepare.frameID = config.frameID;
    prepare.renderSize = {width_, height_};
    prepare.motionVectorScale = {1.f, 1.f};
    prepare.frameTimeDelta = delta;
    prepare.cameraNear = 0.05f;
    prepare.cameraFar = 10000.f;
    prepare.cameraFovAngleVertical = fov;
    prepare.viewSpaceToMetersFactor = 1.f;
    prepare.depth = ffxApiGetResourceDX12(guides_[0].Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    prepare.motionVectors = ffxApiGetResourceDX12(guides_[1].Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    if (!Check(dispatch_(&eye.context, &prepare.header), "Prepare")) return false;
    ffxDispatchDescFrameGeneration gen{};
    gen.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    gen.commandList = list_.Get();
    gen.frameID = config.frameID;
    gen.generationRect = config.generationRect;
    gen.presentColor = ffxApiGetResourceDX12(eye.color.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    gen.outputs[0] = ffxApiGetResourceDX12(eye.output.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    gen.numGeneratedFrames = 1;
    gen.reset = reset;
    gen.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    gen.minMaxLuminance[1] = 1.f;
    return Check(dispatch_(&eye.context, &gen.header), "Generate");
}

void Probe::Sample(ID3D12Resource* texture, UINT slot, D3D12_RESOURCE_STATES state) {
    Barrier(list_.Get(), texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = texture; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = readback_.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = {uint64_t(slot) * kSampleStride, {kColorFormat, kSampleWidth, 1, 1, kSampleBytes}};
    const D3D12_BOX box{width_ / 2, height_ / 2, 0, width_ / 2 + kSampleWidth, height_ / 2 + 1, 1};
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    Barrier(list_.Get(), texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
}

void Probe::ReadResult() {
    if (!pending_ || fence_->GetCompletedValue() < pending_) return;
    pending_ = 0;
    if (fence_->GetCompletedValue() == UINT64_MAX) {
        g_failed.store(true, std::memory_order_relaxed);
        ready_ = false;
        return;
    }
    g_completed.fetch_add(1, std::memory_order_relaxed);
    const uint64_t tick = GetTickCount64();
    if (submitted_ > kInitialLogFrames && tick - lastReportTick_ < 5000) return;
    lastReportTick_ = tick;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, kReadbackBytes};
    if (FAILED(readback_->Map(0, &range, &mapped))) {
        LOGW("[amd-framegen] Could not map output validation readback");
        return;
    }
    const auto* bytes = static_cast<const uint8_t*>(mapped);
    const auto* timestamps = reinterpret_cast<const uint64_t*>(bytes + kTimestampOffset);
    unsigned changed[2]{};
    for (UINT eye = 0; eye < 2; ++eye) {
        const auto* real = bytes + (eye * 2) * kSampleStride;
        const auto* generated = real + kSampleStride;
        for (UINT pixel = 0; pixel < kSampleWidth; ++pixel) {
            if (memcmp(real + pixel * 4, generated + pixel * 4, 3) != 0) ++changed[eye];
        }
    }
    LOGI("[amd-framegen] pair %llu complete: left %.3f ms, right %.3f ms; RGB differs from real in %u/%u L/R pixels of %u; skipped GPU-busy pairs %u",
         (unsigned long long)submitted_, 1000. * double(timestamps[1] - timestamps[0]) / double(frequency_),
         1000. * double(timestamps[3] - timestamps[2]) / double(frequency_), changed[0], changed[1], kSampleWidth, missed_);
    const D3D12_RANGE none{0, 0};
    readback_->Unmap(0, &none);
}

void Probe::Pause() {
    ReadResult();
    reset_ = true;
    lastTick_ = 0;
    if (tried_ && !ready_ && !pending_) Release();
}

void Probe::Right(const Dx12Frame& f, bool haveLeft, bool haveRealPair, float fov) {
    if (!tried_ && haveRealPair) {
        tried_ = true;
        ready_ = Initialize(f);
        g_failed.store(!ready_, std::memory_order_relaxed);
        if (!ready_) LOGW("[amd-framegen] Probe could not initialize");
        return;
    }
    if (!Accept(f)) return;
    if (!haveLeft || !haveRealPair) { reset_ = true; return; }
    if (FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr)) ||
        !blit_.Copy(f.queue, f.backBuffer, D3D12_RESOURCE_STATE_PRESENT, eyes_[1].color.Get(), kReadState)) {
        reset_ = true;
        list_->Close();
        return;
    }
    const uint64_t tick = GetTickCount64();
    const auto gap = lastTick_ ? tick - lastTick_ : 28;
    const auto delta = float(std::clamp<uint64_t>(gap, 1, 100));
    const bool reset = reset_ || gap > 100;
    for (UINT eye = 0; eye < 2; ++eye) {
        list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, eye * 2);
        if (!Dispatch(eyes_[eye], fov, delta, reset)) {
            list_->Close();
            g_failed.store(true, std::memory_order_relaxed);
            ready_ = false;
            return;
        }
        list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, eye * 2 + 1);
        Sample(eyes_[eye].color.Get(), eye * 2, kReadState);
        Sample(eyes_[eye].output.Get(), eye * 2 + 1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    list_->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, readback_.Get(), kTimestampOffset);
    if (FAILED(list_->Close())) {
        g_failed.store(true, std::memory_order_relaxed);
        ready_ = false;
        return;
    }
    ID3D12CommandList* commands[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, commands);
    if (FAILED(queue_->Signal(fence_.Get(), fenceValue_ + 1))) {
        g_failed.store(true, std::memory_order_relaxed);
        ready_ = false;
        return;
    }
    ++fenceValue_;
    ++submitted_;
    pending_ = fenceValue_;
    if (submitted_ <= kInitialLogFrames)
        LOGI("[amd-framegen] pair %llu dispatched, delta %.1f ms, history reset %d",
             (unsigned long long)submitted_, delta, reset);
    lastTick_ = tick;
    reset_ = false;
}

void Probe::Release() {
    if (queue_ && fence_ && fence_->GetCompletedValue() < fenceValue_) {
        if (SUCCEEDED(fence_->SetEventOnCompletion(fenceValue_, nullptr))) ReadResult();
    } else if (pending_) {
        ReadResult();
    }
    blit_.Release();
    for (auto& eye : eyes_) {
        if (eye.context && destroy_) destroy_(&eye.context, nullptr);
        eye.color.Reset(); eye.output.Reset();
    }
    for (auto& guide : guides_) guide.Reset();
    for (auto& upload : uploads_) upload.Reset();
    readback_.Reset(); queries_.Reset(); list_.Reset(); allocator_.Reset();
    fence_.Reset(); queue_.Reset(); device_.Reset();
    if (module_) FreeLibrary(module_);
    module_ = nullptr; destroy_ = nullptr; dispatch_ = nullptr; configure_ = nullptr;
    submitted_ = 0; missed_ = 0; pending_ = 0; fenceValue_ = 0; lastTick_ = 0; lastReportTick_ = 0;
    tried_ = false; ready_ = false; reset_ = true;
}
} // namespace

void AmdFrameGenProbeToggle() {
    const bool next = !Enabled();
    g_override.store(next ? 1 : 0, std::memory_order_relaxed);
    LOGI("[amd-framegen] live test %s (generated frames are counted offscreen)", next ? "on" : "off");
}

AmdFrameGenProbeStats AmdFrameGenProbeGetStats() {
    return {g_completed.load(std::memory_order_relaxed), Enabled(), g_failed.load(std::memory_order_relaxed)};
}

void AmdFrameGenProbePresent(bool replayMode) {
    if (!replayMode || !Enabled()) g_probe.Pause();
}

bool AmdFrameGenProbeLeft(const Dx12Frame& f) { return Enabled() && g_probe.Left(f); }

void AmdFrameGenProbeRight(const Dx12Frame& f, bool haveLeft, bool haveRealPair, float fovY) {
    if (Enabled()) g_probe.Right(f, haveLeft, haveRealPair, fovY);
}

void AmdFrameGenProbeRelease() { g_probe.Release(); }
} // namespace ervr
