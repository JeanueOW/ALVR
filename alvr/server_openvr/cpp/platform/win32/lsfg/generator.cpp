#include "pipeline.hpp"
#include <cassert>
namespace lsfg {
Status FrameGenerator::build(
    ID3D11Device* device,
    const ShaderPack& pack,
    const GeneratorDesc& desc,
    std::unique_ptr<FrameGenerator>& result
) noexcept try {
    result.reset();
    if (!device || !desc.width || !desc.height || desc.width > 16384 || desc.height > 16384
        || !(desc.flow_scale >= 0.25f && desc.flow_scale <= 1)
        || !(desc.ui_threshold >= 0 && desc.ui_threshold <= 1) || desc.algorithm < Algorithm::Lsfg4
        || desc.algorithm > Algorithm::Lsfg3Performance || desc.encoding < InputEncoding::Sdr
        || desc.encoding > InputEncoding::ScRgbSdrRange)
        return { E_INVALIDARG, "Invalid generator parameters" };
    if (desc.color_format != DXGI_FORMAT_R8G8B8A8_UNORM
        && desc.color_format != DXGI_FORMAT_R10G10B10A2_UNORM
        && desc.color_format != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return { E_INVALIDARG, "Unsupported color format" };
    if (desc.algorithm == Algorithm::Lsfg4)
        result = detail::make_four(device, pack, desc);
    else
        result = detail::make_three(device, pack, desc);
    return { };
} catch (Status error) {
    return error;
} catch (...) {
    return { E_OUTOFMEMORY, "Generator initialization failed" };
}

Status FrameGenerator::build_fxfg(
    ID3D11Device* device, const GeneratorDesc& desc, std::unique_ptr<FrameGenerator>& result
) noexcept try {
    result.reset();
    if (!device || desc.width < 32 || desc.height < 32 || desc.width > 16384 || desc.height > 16384
        || !is_fxfg(desc.algorithm) || desc.encoding < InputEncoding::Sdr
        || desc.encoding > InputEncoding::Hdr10Pq)
        return { E_INVALIDARG, "Invalid FXFG generator parameters" };
    if (desc.color_format != DXGI_FORMAT_R8G8B8A8_UNORM
        && desc.color_format != DXGI_FORMAT_R10G10B10A2_UNORM
        && desc.color_format != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return { E_INVALIDARG, "Unsupported color format" };
    result = detail::make_frayxel(device, desc);
    return { };
} catch (Status error) {
    return error;
} catch (...) {
    return { E_OUTOFMEMORY, "FXFG generator initialization failed" };
}

namespace detail {
    static void check(HRESULT hr, const char* reason) {
        if (FAILED(hr))
            throw Status { hr, reason };
    }
    Pipeline::Pipeline(ID3D11Device* device, const ShaderPack& pack, const GeneratorDesc& desc)
        : desc_(desc)
        , size_ { desc.width, desc.height }
        , device_(device) {
        const bool four = desc.algorithm == Algorithm::Lsfg4;
        for (unsigned id = four ? 401u : 254u; id <= (four ? 432u : 302u); ++id) {
            if (id >= 257 && id <= 302
                && ((id >= 280) != (desc.algorithm == Algorithm::Lsfg3Performance)))
                continue;
            auto status = pack.create_shader(device_.Get(), id, &shaders_[id - (four ? 401 : 254)]);
            if (!status)
                throw status;
        }
        for (unsigned i = 0; i < 3; ++i) {
            D3D11_SAMPLER_DESC s { };
            s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            s.AddressU = s.AddressV = s.AddressW
                = i == 2 ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_BORDER;
            s.MaxAnisotropy = 1;
            s.ComparisonFunc = D3D11_COMPARISON_NEVER;
            s.MaxLOD = D3D11_FLOAT32_MAX;
            if (i == 1)
                std::fill_n(s.BorderColor, 4, 1.0f);
            check(device_->CreateSamplerState(&s, &samplers_[i]), "CreateSamplerState failed");
        }
        D3D11_BUFFER_DESC buffer { };
        buffer.ByteWidth = four ? 32 : 48;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        for (unsigned i = 0; i < (four ? 1u : 7u); ++i)
            check(
                device_->CreateBuffer(&buffer, nullptr, &buffers_[i]),
                "Cannot create constant buffer"
            );
        allocate(color_, size_, desc.color_format);
    }
    void Pipeline::allocate(Texture& texture, Size size, DXGI_FORMAT format) {
        D3D11_TEXTURE2D_DESC desc { };
        desc.Width = size.w;
        desc.Height = size.h;
        desc.Format = format;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        ComPtr<ID3D11Texture2D> resource;
        check(
            device_->CreateTexture2D(&desc, nullptr, &resource), "Cannot allocate pipeline texture"
        );
        check(
            device_->CreateShaderResourceView(resource.Get(), nullptr, &texture.srv),
            "Cannot create SRV"
        );
        check(
            device_->CreateUnorderedAccessView(resource.Get(), nullptr, &texture.uav),
            "Cannot create UAV"
        );
        views_.push_back(texture.uav.Get());
    }
    void Pipeline::allocate(std::span<Texture> textures, Size size, DXGI_FORMAT format) {
        for (auto& item : textures)
            allocate(item, size, format);
    }
    void Pipeline::activate() noexcept {
        device_->GetImmediateContext(&context_);
        reset();
    }
    void Pipeline::reset() noexcept {
        frames_ = cur_ = feature_ = 0;
        constexpr float zero[4] { };
        for (auto* view : views_)
            context_->ClearUnorderedAccessViewFloat(view, zero);
    }
    void Pipeline::bind() noexcept {
        sampler(false);
        context_->CSSetSamplers(1, 1, samplers_[2].GetAddressOf());
    }
    void Pipeline::sampler(bool white) noexcept {
        context_->CSSetSamplers(0, 1, samplers_[white ? 1 : 0].GetAddressOf());
    }
    void Pipeline::constants(unsigned level, const void* data) noexcept {
        auto& buffer = buffers_[level];
        if (data)
            context_->UpdateSubresource(buffer.Get(), 0, nullptr, data, 0, 0);
        context_->CSSetConstantBuffers(0, 1, buffer.GetAddressOf());
    }
    void Pipeline::dispatch(unsigned id, Size groups, Bindings inputs, Bindings outputs) noexcept {
        ID3D11ShaderResourceView* srvs[13] { };
        ID3D11UnorderedAccessView* uavs[8] { };
        unsigned count_in = 0, count_out = 0;
        for (auto group : inputs)
            for (auto& t : group) {
                assert(count_in < 13);
                srvs[count_in++] = t.srv.Get();
            }
        for (auto group : outputs)
            for (auto& t : group) {
                assert(count_out < 8);
                uavs[count_out++] = t.uav.Get();
            }
        context_->CSSetShader(shaders_[id - (id >= 401 ? 401 : 254)].Get(), nullptr, 0);
        context_->CSSetShaderResources(0, count_in, srvs);
        context_->CSSetUnorderedAccessViews(0, count_out, uavs, nullptr);
        context_->Dispatch(groups.w, groups.h, 1);
        static ID3D11ShaderResourceView* const no_srv[13] { };
        static ID3D11UnorderedAccessView* const no_uav[8] { };
        context_->CSSetShaderResources(0, count_in, no_srv);
        context_->CSSetUnorderedAccessViews(0, count_out, no_uav, nullptr);
        // Let the GPU start while the other passes are still being recorded.
        if (recorded_++ % 48 == 0)
            context_->Flush();
    }
    Status Pipeline::push_frame(ID3D11ShaderResourceView* input) noexcept {
        if (!input)
            return { E_POINTER, "Missing input SRV" };
        cur_ ^= 1;
        feature_ = (feature_ + 1) % 3;
        recorded_ = 0;
        bind();
        prepare(Texture { input, { } });
        if (auto hr = device_->GetDeviceRemovedReason(); FAILED(hr))
            return { hr, "Device lost during frame preparation" };
        if (frames_ < 2)
            ++frames_;
        return { };
    }
    Status Pipeline::replace_previous(ID3D11ShaderResourceView* input) noexcept {
        if (!input)
            return { E_POINTER, "Missing input SRV" };
        recorded_ = 0;
        bind();
        features(Texture { input, { } });
        // A real-only interval may have skipped push_frame, including right after reset.
        if (!frames_)
            frames_ = 1;
        return { };
    }
    Status Pipeline::generate(float t, ID3D11UnorderedAccessView* target) noexcept {
        if (!ready())
            return { E_PENDING, "Need two input frames" };
        if (!target || !(t > 0 && t < 1))
            return { E_INVALIDARG, "Invalid interpolation time or target" };
        bind();
        interpolate(t, Texture { { }, target });
        if (auto hr = device_->GetDeviceRemovedReason(); FAILED(hr))
            return { hr, "Device lost during interpolation" };
        return { };
    }
} // namespace detail
} // namespace lsfg
