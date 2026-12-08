#include "d3d11-output-renderer.hpp"

#ifdef _WIN32

#include <d3dcompiler.h>
#include <obs-module.h>
#include <graphics/graphics.h>
#include <algorithm>
#include <cstring>

namespace {

constexpr const char *kBlitVertexShaderHLSL = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut main(uint id : SV_VertexID) {
    VSOut o;
    o.uv  = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}
)";

constexpr const char *kBlitPixelShaderHLSL = R"(
Texture2D srcTex : register(t0);
SamplerState srcSamp : register(s0);

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 c = srcTex.Sample(srcSamp, uv);
    return float4(c.rgb, 1.0f);
}
)";

DXGI_FORMAT ToLinearPassThroughFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return fmt;
    }
}

bool MapGsFormatToDxgi(enum gs_color_format gs_fmt, DXGI_FORMAT &out_dxgi, uint32_t &out_bpp) {
    switch (gs_fmt) {
    case GS_BGRA:
    case GS_BGRA_UNORM:
        out_dxgi = DXGI_FORMAT_B8G8R8A8_UNORM;
        out_bpp = 4;
        return true;
    case GS_BGRX:
    case GS_BGRX_UNORM:
        out_dxgi = DXGI_FORMAT_B8G8R8X8_UNORM;
        out_bpp = 4;
        return true;
    case GS_RGBA:
    case GS_RGBA_UNORM:
        out_dxgi = DXGI_FORMAT_R8G8B8A8_UNORM;
        out_bpp = 4;
        return true;
    case GS_R10G10B10A2:
        out_dxgi = DXGI_FORMAT_R10G10B10A2_UNORM;
        out_bpp = 4;
        return true;
    case GS_RGBA16:
        out_dxgi = DXGI_FORMAT_R16G16B16A16_UNORM;
        out_bpp = 8;
        return true;
    case GS_RGBA16F:
        out_dxgi = DXGI_FORMAT_R16G16B16A16_FLOAT;
        out_bpp = 8;
        return true;
    case GS_RGBA32F:
        out_dxgi = DXGI_FORMAT_R32G32B32A32_FLOAT;
        out_bpp = 16;
        return true;
    default:
        return false;
    }
}

bool GetDeviceAdapterLuid(ID3D11Device *dev, LUID &out_luid) {
    if (!dev) return false;
    winrt::com_ptr<IDXGIDevice> dxgi_dev;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(dxgi_dev.put()))) || !dxgi_dev) return false;
    winrt::com_ptr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_dev->GetAdapter(adapter.put())) || !adapter) return false;
    DXGI_ADAPTER_DESC desc = {};
    if (FAILED(adapter->GetDesc(&desc))) return false;
    out_luid = desc.AdapterLuid;
    return true;
}

} // namespace

D3D11OutputRenderer::D3D11OutputRenderer() {}

D3D11OutputRenderer::~D3D11OutputRenderer() {
    Cleanup();
}

void D3D11OutputRenderer::CleanupSharedTextures() {
    for (size_t i = 0; i < SHARED_BUFFER_COUNT; ++i) {
        opened_shared_srvs_[i] = nullptr;
        opened_shared_textures_[i] = nullptr;
        obs_shared_textures_[i] = nullptr;
        if (shared_handles_[i]) {
            if (shared_handles_are_nt_) {
                CloseHandle(shared_handles_[i]);
            }
            shared_handles_[i] = NULL;
        }
        shared_fence_values_[i] = 0;
    }

    opened_producer_fence_ = nullptr;
    obs_producer_fence_ = nullptr;
    if (producer_fence_handle_) {
        CloseHandle(producer_fence_handle_);
        producer_fence_handle_ = NULL;
    }

    shared_handles_are_nt_ = false;
    gpu_shared_ready_ = false;
    shared_width_ = 0;
    shared_height_ = 0;
    shared_format_ = DXGI_FORMAT_UNKNOWN;
    producer_idx_ = 0;
    producer_fence_value_ = 0;
    latest_produced_idx_.store(0, std::memory_order_relaxed);
}

void D3D11OutputRenderer::Cleanup() {
    const bool was_initialized = (device_ != nullptr);
    {
        std::lock_guard<std::mutex> lock(shared_pool_mutex_);
        CleanupSharedTextures();
    }

    {
        std::lock_guard<std::mutex> lock(cpu_frame_mutex_);
        cpu_frame_data_.clear();
        consumer_cpu_copy_.clear();
        cpu_frame_width_ = 0;
        cpu_frame_height_ = 0;
    }

    cpu_upload_srv_ = nullptr;
    cpu_upload_texture_ = nullptr;
    cpu_upload_width_ = 0;
    cpu_upload_height_ = 0;
    cpu_upload_format_ = DXGI_FORMAT_UNKNOWN;

    blit_depth_stencil_ = nullptr;
    blit_blend_ = nullptr;
    blit_rasterizer_ = nullptr;
    blit_sampler_ = nullptr;
    blit_ps_ = nullptr;
    blit_vs_ = nullptr;

    for (size_t i = 0; i < MAX_SCANOUT_BUFFERS; ++i) {
        scanout_rtvs_[i] = nullptr;
        scanout_textures_[i] = nullptr;
    }
    scanout_buffer_count_ = 0;
    scanout_write_idx_ = 0;

    scanout_fence_ = nullptr;
    if (scanout_fence_handle_) {
        CloseHandle(scanout_fence_handle_);
        scanout_fence_handle_ = NULL;
    }
    scanout_fence_value_ = 0;

    context4_ = nullptr;
    context_ = nullptr;
    device5_ = nullptr;
    device_ = nullptr;
    same_adapter_ = false;
    use_cpu_path_.store(false, std::memory_order_relaxed);
    if (was_initialized) {
        blog(LOG_INFO, "[GPU-Clean-Output] D3D11OutputRenderer cleaned up.");
    }
}

void D3D11OutputRenderer::DestroyStagesurf() {
    if (stagesurf_) {
        gs_stagesurface_destroy(stagesurf_);
        stagesurf_ = nullptr;
    }
}

bool D3D11OutputRenderer::IsDeviceRemoved() const {
    if (!device_) return true;
    HRESULT hr = device_->GetDeviceRemovedReason();
    return FAILED(hr);
}

bool D3D11OutputRenderer::InitializeBlitPipeline() {
    if (!device_) return false;

    winrt::com_ptr<ID3DBlob> vs_blob;
    winrt::com_ptr<ID3DBlob> ps_blob;
    winrt::com_ptr<ID3DBlob> err_blob;

    HRESULT hr = D3DCompile(
        kBlitVertexShaderHLSL,
        std::strlen(kBlitVertexShaderHLSL),
        "BlitVS",
        nullptr,
        nullptr,
        "main",
        "vs_4_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        vs_blob.put(),
        err_blob.put()
    );
    if (FAILED(hr) || !vs_blob) {
        blog(LOG_ERROR, "[GPU-Clean-Output] Failed to compile BlitVS: 0x%08X", hr);
        return false;
    }

    err_blob = nullptr;
    hr = D3DCompile(
        kBlitPixelShaderHLSL,
        std::strlen(kBlitPixelShaderHLSL),
        "BlitPS",
        nullptr,
        nullptr,
        "main",
        "ps_4_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        ps_blob.put(),
        err_blob.put()
    );
    if (FAILED(hr) || !ps_blob) {
        blog(LOG_ERROR, "[GPU-Clean-Output] Failed to compile BlitPS: 0x%08X", hr);
        return false;
    }

    hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, blit_vs_.put());
    if (FAILED(hr)) {
        blog(LOG_ERROR, "[GPU-Clean-Output] CreateVertexShader failed: 0x%08X", hr);
        return false;
    }

    hr = device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, blit_ps_.put());
    if (FAILED(hr)) {
        blog(LOG_ERROR, "[GPU-Clean-Output] CreatePixelShader failed: 0x%08X", hr);
        return false;
    }

    D3D11_SAMPLER_DESC samp = {};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device_->CreateSamplerState(&samp, blit_sampler_.put());
    if (FAILED(hr)) return false;

    D3D11_RASTERIZER_DESC rast = {};
    rast.FillMode = D3D11_FILL_SOLID;
    rast.CullMode = D3D11_CULL_NONE;
    rast.DepthClipEnable = FALSE;
    hr = device_->CreateRasterizerState(&rast, blit_rasterizer_.put());
    if (FAILED(hr)) return false;

    D3D11_BLEND_DESC blend = {};
    blend.RenderTarget[0].BlendEnable = FALSE;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = device_->CreateBlendState(&blend, blit_blend_.put());
    if (FAILED(hr)) return false;

    D3D11_DEPTH_STENCIL_DESC ds = {};
    ds.DepthEnable = FALSE;
    ds.StencilEnable = FALSE;
    hr = device_->CreateDepthStencilState(&ds, blit_depth_stencil_.put());
    if (FAILED(hr)) return false;

    return true;
}

bool D3D11OutputRenderer::InitializeOnAdapter(IDXGIAdapter *adapter, uint32_t width, uint32_t height) {
    width_ = width;
    height_ = height;

    if (adapter) {
        DXGI_ADAPTER_DESC desc = {};
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
            adapter_luid_ = desc.AdapterLuid;
        }
    }

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL out_level;

    HRESULT hr = D3D11CreateDevice(
        adapter,
        D3D_DRIVER_TYPE_UNKNOWN, // Must use UNKNOWN when specifying adapter
        nullptr,
        flags,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        device_.put(),
        &out_level,
        context_.put()
    );

    if (FAILED(hr) || !device_ || !context_) {
        blog(LOG_ERROR, "[GPU-Clean-Output] D3D11CreateDevice on WinRT adapter failed: 0x%08X", hr);
        return false;
    }

    // Enable thread-safety lock as defense-in-depth
    winrt::com_ptr<ID3D11Multithread> mt;
    if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(mt.put()))) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    device_->QueryInterface(IID_PPV_ARGS(device5_.put()));
    context_->QueryInterface(IID_PPV_ARGS(context4_.put()));

    // Create shared D3D11 fence for DisplayTask::SetWait GPU-to-Scanout synchronization
    if (device5_) {
        hr = device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(scanout_fence_.put()));
        if (SUCCEEDED(hr) && scanout_fence_) {
            hr = scanout_fence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &scanout_fence_handle_);
            if (FAILED(hr)) {
                blog(LOG_WARNING, "[GPU-Clean-Output] scanout_fence CreateSharedHandle failed: 0x%08X", hr);
                scanout_fence_handle_ = NULL;
            }
        } else {
            blog(LOG_WARNING, "[GPU-Clean-Output] CreateFence failed: 0x%08X", hr);
        }
    }

    if (!InitializeBlitPipeline()) {
        blog(LOG_ERROR, "[GPU-Clean-Output] Failed to initialize 3D RTV blit pipeline.");
        return false;
    }

    blog(LOG_INFO, "[GPU-Clean-Output] D3D11OutputRenderer initialized on WinRT adapter (%ux%u, feature level 0x%X, D3D11.4 Fence=%s)",
        width_, height_, static_cast<int>(out_level), scanout_fence_handle_ ? "OK" : "Fallback");
    return true;
}

bool D3D11OutputRenderer::BindScanoutTargets(const HANDLE *scanoutSharedHandles, size_t count) {
    if (!scanoutSharedHandles || count == 0 || count > MAX_SCANOUT_BUFFERS || !device_) return false;

    for (size_t i = 0; i < MAX_SCANOUT_BUFFERS; ++i) {
        scanout_rtvs_[i] = nullptr;
        scanout_textures_[i] = nullptr;
    }
    scanout_buffer_count_ = 0;
    scanout_write_idx_ = 0;

    winrt::com_ptr<ID3D11Device1> device1;
    device_->QueryInterface(IID_PPV_ARGS(device1.put()));

    const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    for (size_t i = 0; i < count; ++i) {
        if (!scanoutSharedHandles[i]) return false;

        winrt::com_ptr<ID3D11Texture2D> tex;
        HRESULT hr = E_FAIL;

        if (device1) {
            hr = device1->OpenSharedResource1(scanoutSharedHandles[i], IID_PPV_ARGS(tex.put()));
        }
        if (FAILED(hr) || !tex) {
            hr = device_->OpenSharedResource(scanoutSharedHandles[i], IID_PPV_ARGS(tex.put()));
        }
        if (FAILED(hr) || !tex) {
            blog(LOG_ERROR, "[GPU-Clean-Output] BindScanoutTargets[%zu] failed: 0x%08X", i, hr);
            return false;
        }

        D3D11_TEXTURE2D_DESC desc = {};
        tex->GetDesc(&desc);

        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
        rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rtvDesc.Texture2D.MipSlice = 0;
        rtvDesc.Format = desc.Format;

        winrt::com_ptr<ID3D11RenderTargetView> rtv;
        hr = device_->CreateRenderTargetView(tex.get(), &rtvDesc, rtv.put());
        if (FAILED(hr) || !rtv) {
            blog(LOG_ERROR, "[GPU-Clean-Output] CreateRenderTargetView for DisplayPrimary[%zu] (Format=%d) failed: 0x%08X",
                i, static_cast<int>(desc.Format), hr);
            return false;
        }

        // Clear initial garbage in VRAM immediately
        if (context_) {
            context_->ClearRenderTargetView(rtv.get(), clearColor);
        }

        scanout_textures_[i] = tex;
        scanout_rtvs_[i] = rtv;
        blog(LOG_INFO, "[GPU-Clean-Output] Scanout DisplayPrimary[%zu] bound with RTV: %ux%u, Format=%d, BindFlags=0x%X",
            i, desc.Width, desc.Height, static_cast<int>(desc.Format), desc.BindFlags);
    }

    if (context_) {
        context_->Flush();
    }

    scanout_buffer_count_ = count;
    return true;
}

bool D3D11OutputRenderer::InitializeGPUSharedTexture() {
    if (!device_ || width_ == 0 || height_ == 0) return false;

    ID3D11Device *obs_device = static_cast<ID3D11Device*>(gs_get_device_obj());
    if (!obs_device) {
        blog(LOG_ERROR, "[GPU-Clean-Output] OBS primary D3D11 device unavailable.");
        return false;
    }

    LUID obs_luid = { 0, 0 };
    if (!GetDeviceAdapterLuid(obs_device, obs_luid)) {
        blog(LOG_WARNING, "[GPU-Clean-Output] Could not query OBS adapter LUID; defaulting to CPU staging path.");
        same_adapter_ = false;
        use_cpu_path_.store(true, std::memory_order_release);
        return false;
    }

    same_adapter_ = (obs_luid.LowPart == adapter_luid_.LowPart && obs_luid.HighPart == adapter_luid_.HighPart);
    if (!same_adapter_) {
        blog(LOG_INFO, "[GPU-Clean-Output] Cross-GPU setup detected (OBS LUID %u:%d != DisplayCore LUID %u:%d). Using safe CPU-staged -> GPU 3D RTV scanout pipeline.",
            obs_luid.LowPart, obs_luid.HighPart, adapter_luid_.LowPart, adapter_luid_.HighPart);
        std::lock_guard<std::mutex> lock(shared_pool_mutex_);
        CleanupSharedTextures();
        use_cpu_path_.store(true, std::memory_order_release);
        return false;
    }

    // Same adapter: lazily allocate/match exact OBS texture format & dimensions on first frame
    // (or pre-allocate with default BGRA8 here and recreate if OBS canvas format differs).
    std::lock_guard<std::mutex> lock(shared_pool_mutex_);
    if (!EnsureGPUSharedTextures(obs_device, width_, height_, DXGI_FORMAT_B8G8R8A8_UNORM)) {
        use_cpu_path_.store(true, std::memory_order_release);
        return false;
    }

    use_cpu_path_.store(false, std::memory_order_release);
    return true;
}

bool D3D11OutputRenderer::EnsureGPUSharedTextures(ID3D11Device *obs_device, uint32_t tex_w, uint32_t tex_h, DXGI_FORMAT fmt) {
    // Caller must hold shared_pool_mutex_
    if (gpu_shared_ready_ && shared_width_ == tex_w && shared_height_ == tex_h && shared_format_ == fmt) {
        return true;
    }

    CleanupSharedTextures();

    if (!obs_device || !device_ || tex_w == 0 || tex_h == 0 || fmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }

    winrt::com_ptr<ID3D11Device1> device1;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(device1.put()))) || !device1) {
        return false;
    }

    // Create shared producer -> consumer GPU fence for zero-stall synchronization
    winrt::com_ptr<ID3D11Device5> obs_device5;
    if (device5_ && SUCCEEDED(obs_device->QueryInterface(IID_PPV_ARGS(obs_device5.put()))) && obs_device5) {
        HRESULT fhr = obs_device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(obs_producer_fence_.put()));
        if (SUCCEEDED(fhr) && obs_producer_fence_) {
            fhr = obs_producer_fence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &producer_fence_handle_);
            if (SUCCEEDED(fhr) && producer_fence_handle_) {
                fhr = device5_->OpenSharedFence(producer_fence_handle_, IID_PPV_ARGS(opened_producer_fence_.put()));
                if (FAILED(fhr)) {
                    opened_producer_fence_ = nullptr;
                }
            }
        }
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = tex_w;
    desc.Height = tex_h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    bool use_nt_handle = true;

    for (size_t i = 0; i < SHARED_BUFFER_COUNT; ++i) {
        winrt::com_ptr<ID3D11Texture2D> tex;
        HRESULT hr = obs_device->CreateTexture2D(&desc, nullptr, tex.put());
        if (FAILED(hr) || !tex) {
            if (i == 0 && use_nt_handle) {
                use_nt_handle = false;
                desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
                hr = obs_device->CreateTexture2D(&desc, nullptr, tex.put());
            }
            if (FAILED(hr) || !tex) {
                CleanupSharedTextures();
                return false;
            }
        }

        obs_shared_textures_[i] = tex;
        shared_handles_are_nt_ = use_nt_handle;

        if (use_nt_handle) {
            winrt::com_ptr<IDXGIResource1> dxgi_res;
            hr = obs_shared_textures_[i]->QueryInterface(IID_PPV_ARGS(dxgi_res.put()));
            if (SUCCEEDED(hr) && dxgi_res) {
                hr = dxgi_res->CreateSharedHandle(
                    nullptr,
                    DXGI_SHARED_RESOURCE_READ,
                    nullptr,
                    &shared_handles_[i]
                );
            }
        } else {
            winrt::com_ptr<IDXGIResource> dxgi_res;
            hr = obs_shared_textures_[i]->QueryInterface(IID_PPV_ARGS(dxgi_res.put()));
            if (SUCCEEDED(hr) && dxgi_res) {
                hr = dxgi_res->GetSharedHandle(&shared_handles_[i]);
            }
        }

        if (FAILED(hr) || !shared_handles_[i]) {
            CleanupSharedTextures();
            return false;
        }

        if (use_nt_handle) {
            hr = device1->OpenSharedResource1(shared_handles_[i], IID_PPV_ARGS(opened_shared_textures_[i].put()));
        } else {
            hr = device_->OpenSharedResource(shared_handles_[i], IID_PPV_ARGS(opened_shared_textures_[i].put()));
        }

        if (FAILED(hr) || !opened_shared_textures_[i]) {
            blog(LOG_WARNING, "[GPU-Clean-Output] OpenSharedResource failed for shared buffer[%zu]: 0x%08X", i, hr);
            CleanupSharedTextures();
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = fmt;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = 1;

        hr = device_->CreateShaderResourceView(opened_shared_textures_[i].get(), &srvDesc, opened_shared_srvs_[i].put());
        if (FAILED(hr) || !opened_shared_srvs_[i]) {
            blog(LOG_WARNING, "[GPU-Clean-Output] CreateShaderResourceView failed for shared buffer[%zu]: 0x%08X", i, hr);
            CleanupSharedTextures();
            return false;
        }
    }

    shared_width_ = tex_w;
    shared_height_ = tex_h;
    shared_format_ = fmt;
    producer_idx_ = 0;
    latest_produced_idx_.store(0, std::memory_order_release);
    gpu_shared_ready_ = true;

    blog(LOG_INFO, "[GPU-Clean-Output] Triple-Buffer Shared Surface Pool ready (%ux%u, Format=%d, Fence=%s)",
        tex_w, tex_h, static_cast<int>(fmt), opened_producer_fence_ ? "D3D11Fence" : "Flush");
    return true;
}

bool D3D11OutputRenderer::ProducerSubmitFrame(gs_texture_t *obs_tex) {
    if (!obs_tex) return false;

    if (same_adapter_) {
        try {
            ID3D11Texture2D *src = static_cast<ID3D11Texture2D*>(gs_texture_get_obj(obs_tex));
            ID3D11Device *obs_device = static_cast<ID3D11Device*>(gs_get_device_obj());
            if (src && obs_device) {
                D3D11_TEXTURE2D_DESC srcDesc = {};
                src->GetDesc(&srcDesc);
                DXGI_FORMAT concrete_fmt = ToLinearPassThroughFormat(srcDesc.Format);

                winrt::com_ptr<ID3D11DeviceContext> obs_context;
                obs_device->GetImmediateContext(obs_context.put());

                if (obs_context && srcDesc.Width > 0 && srcDesc.Height > 0 && concrete_fmt != DXGI_FORMAT_UNKNOWN) {
                    std::lock_guard<std::mutex> lock(shared_pool_mutex_);
                    if (EnsureGPUSharedTextures(obs_device, srcDesc.Width, srcDesc.Height, concrete_fmt)) {
                        uint32_t cur_idx = producer_idx_;
                        D3D11_BOX box = {};
                        box.right = srcDesc.Width;
                        box.bottom = srcDesc.Height;
                        box.back = 1;

                        obs_context->CopySubresourceRegion(
                            obs_shared_textures_[cur_idx].get(),
                            0, 0, 0, 0,
                            src, 0, &box
                        );

                        if (obs_producer_fence_) {
                            winrt::com_ptr<ID3D11DeviceContext4> obs_ctx4;
                            if (SUCCEEDED(obs_context->QueryInterface(IID_PPV_ARGS(obs_ctx4.put()))) && obs_ctx4) {
                                uint64_t next_val = ++producer_fence_value_;
                                obs_ctx4->Signal(obs_producer_fence_.get(), next_val);
                                shared_fence_values_[cur_idx] = next_val;
                            }
                        }

                        // Crucial: flush OBS command queue so the consumer device sees completed GPU work
                        obs_context->Flush();

                        latest_produced_idx_.store(cur_idx, std::memory_order_release);
                        use_cpu_path_.store(false, std::memory_order_release);
                        producer_idx_ = (producer_idx_ + 1) % SHARED_BUFFER_COUNT;
                        return true;
                    }
                }
            }
        } catch (...) {
            // Fall through to safe CPU staging path
        }
    }

    return ProducerStageFrameCPU(obs_tex);
}

bool D3D11OutputRenderer::ProducerStageFrameCPU(gs_texture_t *obs_tex) {
    if (!obs_tex) return false;

    try {
        uint32_t tex_w = gs_texture_get_width(obs_tex);
        uint32_t tex_h = gs_texture_get_height(obs_tex);
        if (tex_w == 0 || tex_h == 0) return false;

        enum gs_color_format gs_fmt = gs_texture_get_color_format(obs_tex);
        DXGI_FORMAT dxgi_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        uint32_t bpp = 4;
        if (!MapGsFormatToDxgi(gs_fmt, dxgi_fmt, bpp)) {
            gs_fmt = GS_BGRA;
            dxgi_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
            bpp = 4;
        }

        if (stagesurf_) {
            if (gs_stagesurface_get_width(stagesurf_) != tex_w ||
                gs_stagesurface_get_height(stagesurf_) != tex_h ||
                gs_stagesurface_get_color_format(stagesurf_) != gs_fmt) {
                gs_stagesurface_destroy(stagesurf_);
                stagesurf_ = nullptr;
            }
        }

        if (!stagesurf_) {
            stagesurf_ = gs_stagesurface_create(tex_w, tex_h, gs_fmt);
            if (!stagesurf_) return false;
        }

        gs_stage_texture(stagesurf_, obs_tex);

        uint8_t *data = nullptr;
        uint32_t linesize = 0;
        if (!gs_stagesurface_map(stagesurf_, &data, &linesize) || !data) {
            return false;
        }

        const size_t row_bytes = static_cast<size_t>(tex_w) * bpp;
        const size_t total_bytes = row_bytes * tex_h;

        {
            std::lock_guard<std::mutex> lock(cpu_frame_mutex_);
            if (cpu_frame_data_.size() != total_bytes) {
                cpu_frame_data_.resize(total_bytes);
            }
            for (uint32_t y = 0; y < tex_h; ++y) {
                std::memcpy(cpu_frame_data_.data() + static_cast<size_t>(y) * row_bytes,
                            data + static_cast<size_t>(y) * linesize,
                            row_bytes);
            }
            cpu_frame_width_ = tex_w;
            cpu_frame_height_ = tex_h;
            cpu_frame_bpp_ = bpp;
            cpu_frame_format_ = dxgi_fmt;
        }

        gs_stagesurface_unmap(stagesurf_);
        use_cpu_path_.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

bool D3D11OutputRenderer::EnsureCpuUploadTexture(uint32_t tex_w, uint32_t tex_h, DXGI_FORMAT fmt) {
    if (cpu_upload_texture_ && cpu_upload_srv_ &&
        cpu_upload_width_ == tex_w && cpu_upload_height_ == tex_h && cpu_upload_format_ == fmt) {
        return true;
    }

    cpu_upload_srv_ = nullptr;
    cpu_upload_texture_ = nullptr;
    cpu_upload_width_ = 0;
    cpu_upload_height_ = 0;
    cpu_upload_format_ = DXGI_FORMAT_UNKNOWN;

    if (!device_ || tex_w == 0 || tex_h == 0) return false;

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = tex_w;
    desc.Height = tex_h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, cpu_upload_texture_.put());
    if (FAILED(hr) || !cpu_upload_texture_) {
        blog(LOG_ERROR, "[GPU-Clean-Output] CreateTexture2D for CPU upload texture failed: 0x%08X", hr);
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = fmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    hr = device_->CreateShaderResourceView(cpu_upload_texture_.get(), &srvDesc, cpu_upload_srv_.put());
    if (FAILED(hr) || !cpu_upload_srv_) {
        cpu_upload_texture_ = nullptr;
        return false;
    }

    cpu_upload_width_ = tex_w;
    cpu_upload_height_ = tex_h;
    cpu_upload_format_ = fmt;
    return true;
}

bool D3D11OutputRenderer::RenderSrvToScanout(ID3D11ShaderResourceView *srv, uint32_t &outBufferIndex, uint64_t &outFenceValue) {
    if (!context_ || !srv || scanout_buffer_count_ == 0 || !blit_vs_ || !blit_ps_) return false;

    uint32_t idx = scanout_write_idx_;
    ID3D11RenderTargetView *rtv = scanout_rtvs_[idx].get();
    if (!rtv) return false;

    const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    context_->ClearRenderTargetView(rtv, clearColor);

    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(width_);
    vp.Height = static_cast<float>(height_);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    context_->RSSetViewports(1, &vp);
    context_->RSSetState(blit_rasterizer_.get());
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    const float blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    context_->OMSetBlendState(blit_blend_.get(), blendFactor, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(blit_depth_stencil_.get(), 0);

    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(blit_vs_.get(), nullptr, 0);
    context_->PSSetShader(blit_ps_.get(), nullptr, 0);

    ID3D11SamplerState *sampler = blit_sampler_.get();
    context_->PSSetSamplers(0, 1, &sampler);
    context_->PSSetShaderResources(0, 1, &srv);

    context_->Draw(3, 0);

    // Explicitly unbind SRV and RTV to close the render pass cleanly before fence signal & scanout
    ID3D11ShaderResourceView *nullSrv = nullptr;
    ID3D11RenderTargetView *nullRtv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);
    context_->OMSetRenderTargets(1, &nullRtv, nullptr);

    uint64_t signaled_val = 0;
    if (context4_ && scanout_fence_) {
        signaled_val = ++scanout_fence_value_;
        context4_->Signal(scanout_fence_.get(), signaled_val);
    }

    context_->Flush();

    outBufferIndex = idx;
    outFenceValue = signaled_val;
    scanout_write_idx_ = (scanout_write_idx_ + 1) % static_cast<uint32_t>(scanout_buffer_count_);
    return true;
}

bool D3D11OutputRenderer::ConsumerPresentFrame(uint32_t &outBufferIndex, uint64_t &outFenceValue) {
    if (!context_ || scanout_buffer_count_ == 0) return false;

    try {
        if (!use_cpu_path_.load(std::memory_order_acquire)) {
            winrt::com_ptr<ID3D11ShaderResourceView> srv;
            winrt::com_ptr<ID3D11Fence> wait_fence;
            uint64_t wait_val = 0;

            {
                std::lock_guard<std::mutex> lock(shared_pool_mutex_);
                uint32_t cur_idx = latest_produced_idx_.load(std::memory_order_acquire);
                if (!gpu_shared_ready_ || cur_idx >= SHARED_BUFFER_COUNT || !opened_shared_srvs_[cur_idx]) {
                    return false;
                }
                srv = opened_shared_srvs_[cur_idx];
                wait_fence = opened_producer_fence_;
                wait_val = shared_fence_values_[cur_idx];
            }

            if (context4_ && wait_fence && wait_val > 0) {
                context4_->Wait(wait_fence.get(), wait_val);
            }

            return RenderSrvToScanout(srv.get(), outBufferIndex, outFenceValue);
        }

        // Safe Cross-GPU / CPU-staged upload path: upload into DYNAMIC texture -> 3D RTV draw to DisplayPrimary
        uint32_t tex_w = 0;
        uint32_t tex_h = 0;
        uint32_t bpp = 4;
        DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;

        {
            std::lock_guard<std::mutex> lock(cpu_frame_mutex_);
            if (cpu_frame_data_.empty() || cpu_frame_width_ == 0 || cpu_frame_height_ == 0) {
                return false;
            }
            tex_w = cpu_frame_width_;
            tex_h = cpu_frame_height_;
            bpp = cpu_frame_bpp_;
            fmt = cpu_frame_format_;
            consumer_cpu_copy_.assign(cpu_frame_data_.begin(), cpu_frame_data_.end());
        }

        if (!EnsureCpuUploadTexture(tex_w, tex_h, fmt)) {
            return false;
        }

        D3D11_MAPPED_SUBRESOURCE mapped = {};
        HRESULT hr = context_->Map(cpu_upload_texture_.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) {
            return false;
        }

        const size_t row_bytes = static_cast<size_t>(tex_w) * bpp;
        uint8_t *dst = static_cast<uint8_t*>(mapped.pData);
        const uint8_t *src = consumer_cpu_copy_.data();
        for (uint32_t y = 0; y < tex_h; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * mapped.RowPitch,
                        src + static_cast<size_t>(y) * row_bytes,
                        row_bytes);
        }
        context_->Unmap(cpu_upload_texture_.get(), 0);

        return RenderSrvToScanout(cpu_upload_srv_.get(), outBufferIndex, outFenceValue);
    } catch (...) {
        return false;
    }
}

#else

#include "special-display-manager.hpp"
#include <cstring>
#include <algorithm>

void D3D11OutputRenderer::Cleanup()
{
    DestroyStagesurf();
    manager_ = nullptr;
}

void D3D11OutputRenderer::DestroyStagesurf()
{
    if (stagesurf_) {
        gs_stagesurface_destroy(stagesurf_);
        stagesurf_ = nullptr;
    }
}

bool D3D11OutputRenderer::CopyFrameToScanout(gs_texture_t *obs_tex)
{
    if (!obs_tex || !manager_ || !manager_->GetFrameBuffer())
        return false;
    const uint32_t width = std::min(gs_texture_get_width(obs_tex), width_);
    const uint32_t height = std::min(gs_texture_get_height(obs_tex), height_);
    if (!width || !height)
        return false;
    if (!stagesurf_ || gs_stagesurface_get_width(stagesurf_) != width ||
        gs_stagesurface_get_height(stagesurf_) != height) {
        DestroyStagesurf();
        stagesurf_ = gs_stagesurface_create(width, height, GS_BGRA);
    }
    if (!stagesurf_)
        return false;
    gs_stage_texture(stagesurf_, obs_tex);
    uint8_t *data = nullptr;
    uint32_t linesize = 0;
    if (!gs_stagesurface_map(stagesurf_, &data, &linesize) || !data)
        return false;
    uint8_t *destination = manager_->GetFrameBuffer();
    const uint32_t destination_pitch = manager_->GetFrameBufferPitch();
    for (uint32_t row = 0; row < height; ++row)
        std::memcpy(destination + row * destination_pitch, data + row * linesize, width * 4);
    gs_stagesurface_unmap(stagesurf_);
    return true;
}

#endif
