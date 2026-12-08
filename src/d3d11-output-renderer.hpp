#pragma once

#ifdef _WIN32

#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <dxgi1_6.h>
#include <winrt/base.h>
#include <obs-module.h>
#include <graphics/graphics.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

constexpr size_t SHARED_BUFFER_COUNT = 3;
constexpr size_t MAX_SCANOUT_BUFFERS = 2;

class D3D11OutputRenderer {
public:
    D3D11OutputRenderer();
    ~D3D11OutputRenderer();

    // Initialize a separate D3D11 device on the given adapter for scanout (plus 3D RTV blit pipeline & fence)
    bool InitializeOnAdapter(IDXGIAdapter *adapter, uint32_t width, uint32_t height);

    // Bind double-buffered scanout target textures & RTVs from DisplaySurface shared handles
    bool BindScanoutTargets(const HANDLE *scanoutSharedHandles, size_t count);

    // Single-handle convenience wrapper
    bool BindScanoutTarget(HANDLE scanoutSharedHandle) {
        return BindScanoutTargets(&scanoutSharedHandle, 1);
    }

    // Shared NT handle for the D3D11 scanout fence (to import into SpecialDisplayManager::ImportFence)
    HANDLE GetScanoutFenceHandle() const { return scanout_fence_handle_; }

    // Probe OBS adapter compatibility and initialize same-adapter GPU shared pipeline if supported
    bool InitializeGPUSharedTexture();

    // Producer (OBS GS thread): submit frame either via same-GPU shared texture + fence OR safe CPU staging bounce buffer.
    // Never touches the scanout D3D11 ImmediateContext from the OBS thread.
    bool ProducerSubmitFrame(gs_texture_t *obs_tex);

    // Consumer (Worker thread): render latest submitted frame into the next off-screen DisplayPrimary RTV
    // via 3D fullscreen triangle pass, unbind RTV, signal scanout fence, and flush.
    bool ConsumerPresentFrame(uint32_t &outBufferIndex, uint64_t &outFenceValue);

    void Cleanup();

    // Destroy stagesurf (must be called in OBS GS context)
    void DestroyStagesurf();
    bool HasStagesurf() const { return stagesurf_ != nullptr; }

    bool IsDeviceRemoved() const;

private:
    bool InitializeBlitPipeline();
    bool EnsureGPUSharedTextures(ID3D11Device *obs_device, uint32_t tex_w, uint32_t tex_h, DXGI_FORMAT fmt);
    void CleanupSharedTextures();
    bool ProducerStageFrameCPU(gs_texture_t *obs_tex);
    bool EnsureCpuUploadTexture(uint32_t tex_w, uint32_t tex_h, DXGI_FORMAT fmt);
    bool RenderSrvToScanout(ID3D11ShaderResourceView *srv, uint32_t &outBufferIndex, uint64_t &outFenceValue);

    // Separate D3D11 device for scanout (matches WinRT adapter)
    winrt::com_ptr<ID3D11Device> device_;
    winrt::com_ptr<ID3D11Device5> device5_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    winrt::com_ptr<ID3D11DeviceContext4> context4_;
    LUID adapter_luid_{ 0, 0 };

    // Double-buffered DisplayPrimary textures & RTVs
    std::array<winrt::com_ptr<ID3D11Texture2D>, MAX_SCANOUT_BUFFERS> scanout_textures_;
    std::array<winrt::com_ptr<ID3D11RenderTargetView>, MAX_SCANOUT_BUFFERS> scanout_rtvs_;
    size_t scanout_buffer_count_{ 0 };
    uint32_t scanout_write_idx_{ 0 };

    // Shared D3D11 -> DisplayCore fence
    winrt::com_ptr<ID3D11Fence> scanout_fence_;
    HANDLE scanout_fence_handle_{ NULL };
    uint64_t scanout_fence_value_{ 0 };

    // 3D Fullscreen triangle blit pipeline (renders into DisplayPrimary RTV for proper AMD DCC/format handling)
    winrt::com_ptr<ID3D11VertexShader> blit_vs_;
    winrt::com_ptr<ID3D11PixelShader> blit_ps_;
    winrt::com_ptr<ID3D11SamplerState> blit_sampler_;
    winrt::com_ptr<ID3D11RasterizerState> blit_rasterizer_;
    winrt::com_ptr<ID3D11BlendState> blit_blend_;
    winrt::com_ptr<ID3D11DepthStencilState> blit_depth_stencil_;

    // Same-adapter Triple-Buffered shared textures + cross-device GPU fence
    std::mutex shared_pool_mutex_;
    bool same_adapter_{ false };
    bool gpu_shared_ready_{ false };
    uint32_t shared_width_{ 0 };
    uint32_t shared_height_{ 0 };
    DXGI_FORMAT shared_format_{ DXGI_FORMAT_UNKNOWN };
    std::array<winrt::com_ptr<ID3D11Texture2D>, SHARED_BUFFER_COUNT> obs_shared_textures_;
    std::array<winrt::com_ptr<ID3D11Texture2D>, SHARED_BUFFER_COUNT> opened_shared_textures_;
    std::array<winrt::com_ptr<ID3D11ShaderResourceView>, SHARED_BUFFER_COUNT> opened_shared_srvs_;
    std::array<HANDLE, SHARED_BUFFER_COUNT> shared_handles_{ NULL, NULL, NULL };
    bool shared_handles_are_nt_{ false };
    std::array<uint64_t, SHARED_BUFFER_COUNT> shared_fence_values_{ 0, 0, 0 };

    winrt::com_ptr<ID3D11Fence> obs_producer_fence_;
    winrt::com_ptr<ID3D11Fence> opened_producer_fence_;
    HANDLE producer_fence_handle_{ NULL };
    uint64_t producer_fence_value_{ 0 };

    std::atomic<uint32_t> latest_produced_idx_{ 0 };
    uint32_t producer_idx_{ 0 };

    // Thread-safe CPU staging bounce path (used on Cross-GPU setups like NVIDIA -> AMD iGPU)
    std::atomic<bool> use_cpu_path_{ false };
    gs_stagesurf_t *stagesurf_{ nullptr };
    std::mutex cpu_frame_mutex_;
    std::vector<uint8_t> cpu_frame_data_;
    std::vector<uint8_t> consumer_cpu_copy_;
    uint32_t cpu_frame_width_{ 0 };
    uint32_t cpu_frame_height_{ 0 };
    uint32_t cpu_frame_bpp_{ 4 };
    DXGI_FORMAT cpu_frame_format_{ DXGI_FORMAT_B8G8R8A8_UNORM };

    // Dynamic upload texture on scanout device (never updates DisplayPrimary directly via UpdateSubresource)
    winrt::com_ptr<ID3D11Texture2D> cpu_upload_texture_;
    winrt::com_ptr<ID3D11ShaderResourceView> cpu_upload_srv_;
    uint32_t cpu_upload_width_{ 0 };
    uint32_t cpu_upload_height_{ 0 };
    DXGI_FORMAT cpu_upload_format_{ DXGI_FORMAT_UNKNOWN };

    uint32_t width_{ 0 };
    uint32_t height_{ 0 };
};

#else

#include <obs-module.h>
#include <graphics/graphics.h>
#include <cstdint>

class SpecialDisplayManager;
class D3D11OutputRenderer {
public:
    D3D11OutputRenderer() = default;
    ~D3D11OutputRenderer() { Cleanup(); }
    bool InitializeOnAdapter(SpecialDisplayManager *, uint32_t width, uint32_t height) {
        width_ = width; height_ = height; return true;
    }
    bool BindScanoutTarget(SpecialDisplayManager *manager) { manager_ = manager; return manager_ != nullptr; }
    bool InitializeGPUSharedTexture() { return false; }
    bool ProducerCopyFrameGPU(gs_texture_t *) { return false; }
    bool ConsumerPresentFrameGPU() { return false; }
    bool CopyFrameToScanout(gs_texture_t *texture);
    void Cleanup();
    void DestroyStagesurf();
    bool HasStagesurf() const { return stagesurf_ != nullptr; }
    bool IsDeviceRemoved() const { return false; }
private:
    SpecialDisplayManager *manager_{nullptr};
    gs_stagesurf_t *stagesurf_{nullptr};
    uint32_t width_{0};
    uint32_t height_{0};
};

#endif
