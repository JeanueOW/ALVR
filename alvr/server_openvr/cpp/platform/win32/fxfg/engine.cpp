// ALVR's adapter for Frayxel v0.9.2. The other files here are vendored from its source, because
// upstream has no tag or Windows package of that version:
// https://github.com/shiquc/Frayxel-Frame-Generation at 8d2c3e902c70
// Only frayxel.h is changed, for FRAYXEL_STATIC. build.rs compiles and embeds the shaders.
#include "../lsfg/pipeline.hpp"
#include "d3d11_batch.h"
#include "frayxel.h"
#include "phase_times.h"
#include <cmath>
#include <memory>

namespace lsfg::detail {
namespace {
    class Frayxel final : public FrameGenerator {
        std::unique_ptr<FxContext, decltype(&fxDestroy)> ctx_ { nullptr, fxDestroy };
        ID3D11ShaderResourceView* prev_ = nullptr;
        ID3D11ShaderResourceView* cur_ = nullptr;
        bool replaced_ = false;
        bool ready_ = false;

    public:
        Frayxel(ID3D11Device* device, const GeneratorDesc& desc) {
            const wchar_t* shader = desc.algorithm == Algorithm::FxfgPerformance
                ? FX_SHADER_PERFORMANCE
                : FX_SHADER_STANDARD;
            const unsigned color = desc.encoding == InputEncoding::Hdr10Pq ? FX_COLOR_HDR10_PQ
                : (desc.encoding == InputEncoding::ScRgbHdr
                   || desc.encoding == InputEncoding::ScRgbSdrRange)
                ? FX_COLOR_SCRGB
                : FX_COLOR_SDR;
            ctx_.reset(fxCreateD3D11Ex(shader, device, color));
            if (!ctx_)
                throw Status { E_FAIL, fxLastError() };
            if (desc.algorithm == Algorithm::FxfgPerformance && fxSetHalfFlow(ctx_.get(), 1))
                throw Status { E_FAIL, fxLastError() };
            if (color == FX_COLOR_SDR
                && (desc.algorithm == Algorithm::FxfgBalanced
                    || desc.algorithm == Algorithm::FxfgPerformance)) {
                // Best-effort compact UNORM8 luminance; falls back to FP16 on older GPUs.
                fx11::enableCompactLuma(ctx_.get());
            }
            unsigned flags = 0;
            constexpr unsigned required = FX_FORMAT_INPUT | FX_FORMAT_OUTPUT;
            if (fxQueryFormatD3D11(ctx_.get(), desc.color_format, &flags)
                || (flags & required) != required)
                throw Status { E_INVALIDARG, "Unsupported texture format for FXFG" };
            try {
                fx11::prepare(ctx_.get(), desc.width, desc.height, true);
            } catch (const std::exception&) {
                throw Status { E_FAIL, "Cannot prepare FXFG resources" };
            }
        }

        void activate() noexcept override { reset(); }

        void reset() noexcept override {
            prev_ = nullptr;
            cur_ = nullptr;
            replaced_ = false;
            ready_ = false;
        }

        bool ready() const noexcept override { return ready_; }

        Status replace_previous(ID3D11ShaderResourceView* input) noexcept override {
            if (!input)
                return { E_POINTER, "Missing input SRV" };
            prev_ = input;
            replaced_ = true;
            ready_ = false;
            return { };
        }

        Status push_frame(ID3D11ShaderResourceView* input) noexcept override {
            if (!input)
                return { E_POINTER, "Missing input SRV" };
            if (!replaced_)
                prev_ = cur_;
            cur_ = input;
            replaced_ = false;
            if (!prev_) {
                ready_ = false;
                return { };
            }
            ID3D11UnorderedAccessView* none = nullptr;
            const int rc = fx11::submitBatch(
                ctx_.get(),
                prev_,
                cur_,
                nullptr,
                2,
                &none,
                1,
                true,
                false,
                nullptr,
                nullptr,
                fxphase::Stage::Estimate
            );
            if (rc != 0) {
                ready_ = false;
                return { E_FAIL, fxLastError() };
            }
            ready_ = true;
            return { };
        }

        Status generate(float t, ID3D11UnorderedAccessView* target) noexcept override {
            if (!ready_ || !prev_ || !cur_)
                return { E_PENDING, "Need two input frames" };
            if (!target || !(t > 0 && t < 1))
                return { E_INVALIDARG, "Invalid interpolation time or target" };
            const float* times = std::abs(t - 0.5f) < 1e-5f ? nullptr : &t;
            const int rc = fx11::submitBatch(
                ctx_.get(),
                prev_,
                cur_,
                nullptr,
                2,
                &target,
                1,
                true,
                false,
                nullptr,
                times,
                fxphase::Stage::Compose
            );
            if (rc != 0)
                return { E_FAIL, fxLastError() };
            return { };
        }
    };
} // namespace

std::unique_ptr<FrameGenerator> make_frayxel(ID3D11Device* device, const GeneratorDesc& desc) {
    return std::make_unique<Frayxel>(device, desc);
}
} // namespace lsfg::detail
