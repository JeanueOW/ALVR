#pragma once
#include "layout.hpp"
#include <initializer_list>
#include <span>

namespace lsfg::detail {
struct Texture {
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
};
template <size_t N> using Textures = std::array<Texture, N>;
struct Slots : std::span<const Texture> {
    Slots(const Texture& texture)
        : span(&texture, 1) { }
    template <size_t N>
    Slots(const Textures<N>& items)
        : span(items) { }
    Slots(std::span<const Texture> items)
        : span(items) { }
};
using Bindings = std::initializer_list<Slots>;
class Pipeline : public FrameGenerator {
public:
    Pipeline(ID3D11Device* device, const ShaderPack& pack, const GeneratorDesc& desc);
    Status push_frame(ID3D11ShaderResourceView* input) noexcept final;
    Status replace_previous(ID3D11ShaderResourceView* input) noexcept final;
    Status generate(float t, ID3D11UnorderedAccessView* target) noexcept final;
    void activate() noexcept override;
    void reset() noexcept final;
    bool ready() const noexcept final { return frames_ >= 2; }

protected:
    virtual void prepare(const Texture& input) noexcept = 0;
    virtual void features(const Texture& input) noexcept = 0;
    virtual void interpolate(float t, const Texture& target) noexcept = 0;
    void allocate(Texture& texture, Size size, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM);
    void allocate(
        std::span<Texture> textures, Size size, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM
    );
    void dispatch(unsigned id, Size groups, Bindings inputs, Bindings outputs) noexcept;
    void sampler(bool white) noexcept;
    void constants(unsigned level, const void* data = nullptr) noexcept;
    const GeneratorDesc desc_;
    const Size size_;
    Textures<2> color_;
    unsigned cur_ = 0, feature_ = 0;
    const Texture empty_;

private:
    void bind() noexcept;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Device> device_;
    std::array<ComPtr<ID3D11ComputeShader>, 49> shaders_;
    std::array<ComPtr<ID3D11Buffer>, 7> buffers_;
    std::array<ComPtr<ID3D11SamplerState>, 3> samplers_;
    std::vector<ID3D11UnorderedAccessView*> views_;
    unsigned frames_ = 0, recorded_ = 0;
};
std::unique_ptr<FrameGenerator> make_four(ID3D11Device*, const ShaderPack&, const GeneratorDesc&);
std::unique_ptr<FrameGenerator> make_three(ID3D11Device*, const ShaderPack&, const GeneratorDesc&);
std::unique_ptr<FrameGenerator> make_frayxel(ID3D11Device*, const GeneratorDesc&);
} // namespace lsfg::detail
