#include "pipeline.hpp"
namespace lsfg::detail {
namespace {
    constexpr auto rg = DXGI_FORMAT_R16G16_FLOAT;
    constexpr auto r = DXGI_FORMAT_R16_FLOAT;
    struct Direction {
        Textures<10> flow, mask, secondary;
        Textures<3> refined;
    };
    class Four final : public Pipeline {
        Layout4 layout_;
        Textures<10> pyramid_;
        Textures<4> features_[2][10];
        Textures<2> half_[2], quality_;
        Textures<8> scratch_[12];
        Direction a_, b_;
        Texture ui_mask_, ui_acc_;
        struct Constants {
            unsigned offset[2], advanced, hdr;
            float inverse, t, pad[2];
        } cb_ { };
        static_assert(sizeof(Constants) == 32);

    public:
        Four(ID3D11Device* device, const ShaderPack& pack, const GeneratorDesc& desc)
            : Pipeline(device, pack, desc)
            , layout_(size_, desc.flow_scale) {
            if (!layout_.levels)
                throw Status { E_INVALIDARG, "LSFG4 flow resolution too small" };
            cb_.advanced = desc.encoding == InputEncoding::ScRgbSdrRange;
            cb_.hdr = desc.encoding == InputEncoding::ScRgbHdr;
            cb_.inverse = 1 / desc.flow_scale;
            for (auto& pair : half_)
                allocate(pair, layout_.f(1));
            for (unsigned i = 0; i < layout_.levels + 2; ++i)
                allocate(std::span(scratch_[i]).first(i ? 8 : 6), layout_.f(i + 1));
            for (unsigned i = 0; i < layout_.levels; ++i) {
                allocate(pyramid_[i], layout_.f(i));
                const Size size = layout_.f(i + 2);
                for (auto& frame : features_)
                    allocate(frame[i], size);
                for (auto* d : { &a_, &b_ }) {
                    allocate(d->flow[i], size, rg);
                    allocate(d->mask[i], size, r);
                    allocate(d->secondary[i], size, r);
                }
            }
            for (unsigned i = 0; i < 3; ++i) {
                allocate(a_.refined[i], layout_.f(i + 2), rg);
                allocate(b_.refined[i], layout_.f(i + 2), rg);
            }
            allocate(quality_, layout_.f(2), r);
            if (desc.ui_detection) {
                allocate(ui_mask_, layout_.f(1), DXGI_FORMAT_R8_UNORM);
                allocate(ui_acc_, layout_.f(1), r);
            }
        }
        Motion motion() const noexcept override {
            return { { a_.flow[0].srv.Get(),
                       b_.flow[0].srv.Get(),
                       a_.refined[0].srv.Get(),
                       b_.refined[0].srv.Get() },
                     cb_.inverse,
                     false };
        }

    private:
        void extract(unsigned i) noexcept {
            auto s1 = layout_.f(i + 1).ceil_div(8, 8), s2 = layout_.f(i + 2).ceil_div(8, 8);
            Slots p = scratch_[i], q = scratch_[i + 1];
            Slots x = i ? p.subspan(4, 2) : std::span<const Texture>(half_[cur_]);
            dispatch(416, s1, { pyramid_[i] }, { p.first(2) });
            dispatch(417, s1, { p.first(2) }, { p.subspan(2, 2) });
            dispatch(418, s1, { p.first(4) }, { x });
            dispatch(419, s2, { x }, { q.first(4) });
            dispatch(420, s2, { x, q.first(4) }, { q.last(4) });
            dispatch(421, s2, { q.last(4) }, { features_[cur_][i] });
        }
        void detect_ui() noexcept {
            Slots p = scratch_[0], q = scratch_[1];
            const auto s1 = layout_.f(1).ceil_div(8, 8), s2 = layout_.f(2).ceil_div(8, 8);
            auto x = q.first(2), y = q.subspan(2, 2);
            dispatch(427, s1, { half_[cur_ ^ 1], half_[cur_] }, { p.first(2) });
            dispatch(428, s2, { p.first(2), ui_acc_ }, { y });
            dispatch(429, s2, { y }, { x });
            dispatch(430, s2, { x }, { y });
            dispatch(431, s1, { y }, { ui_mask_, ui_acc_ });
        }
        void estimate(unsigned i, Direction& d, unsigned from, bool refine) noexcept {
            const auto sa = layout_.f(i + 2).ceil_div(8, 4), sb = layout_.f(i + 3).ceil_div(8, 4);
            Slots p = scratch_[i + 1], q = scratch_[i + 2];
            const auto& prev = features_[from][i];
            const auto& cur = features_[from ^ 1][i];
            const auto x = q.first(4), y = q.last(4);
            if (refine) {
                const auto& parent = i + 1 < 3 ? d.refined[i + 1] : empty_;
                dispatch(411, sa, { prev, cur, parent }, { p.first(4) });
                dispatch(412, sb, { p.first(4) }, { x });
                dispatch(413, sb, { x }, { y });
                dispatch(414, sb, { y }, { x });
                dispatch(432, sa, { x }, { p.first(4) });
                dispatch(415, sa, { p.first(4), parent }, { d.refined[i] });
            } else {
                const auto& parent = i + 1 < layout_.levels ? d.flow[i + 1] : empty_;
                dispatch(405, sa, { prev, cur, parent }, { p.first(3) });
                dispatch(406, sb, { p.first(3) }, { x });
                dispatch(407, sb, { x }, { y });
                dispatch(408, sb, { y }, { x });
                dispatch(409, sb, { x }, { y });
                dispatch(432, sa, { y }, { p.first(4) });
                dispatch(410, sa, { p.first(4), parent }, { d.flow[i] });
            }
        }
        void mask(unsigned i, Direction& d, unsigned from) noexcept {
            const auto sa = layout_.f(i + 2).ceil_div(8, 4), sb = layout_.f(i + 3).ceil_div(8, 4);
            Slots p = scratch_[i + 1], q = scratch_[i + 2];
            const auto x = q.first(2), y = q.subspan(2, 2);
            const bool parent = i + 1 < layout_.levels;
            dispatch(
                422,
                sa,
                { features_[from][i],
                  features_[from ^ 1][i],
                  d.flow[i],
                  i < 3 ? d.refined[i] : empty_ },
                { p.first(2) }
            );
            dispatch(423, sb, { p.first(2) }, { x });
            dispatch(424, sb, { x }, { y });
            dispatch(425, sb, { y }, { x });
            dispatch(432, sa, { x }, { p.first(2) });
            dispatch(
                426,
                sa,
                { p.first(2),
                  parent ? d.mask[i + 1] : empty_,
                  parent ? d.secondary[i + 1] : empty_ },
                { d.mask[i], d.secondary[i] }
            );
        }
        void features(const Texture& input) noexcept override {
            constants(0, &cb_);
            Slots pyramid = pyramid_;
            dispatch(401, size_.ceil_div(64, 64), { input }, { color_[cur_], pyramid.first(7) });
            if (layout_.levels > 7)
                dispatch(
                    402, layout_.flow.ceil_div(512, 512), { pyramid_[6] }, { pyramid.last(3) }
                );
            for (unsigned i = layout_.levels; i--;)
                extract(i);
        }
        void prepare(const Texture& input) noexcept override {
            features(input);
            if (desc_.ui_detection)
                detect_ui();
            for (unsigned i = layout_.levels; i--;) {
                estimate(i, a_, cur_ ^ 1, false);
                estimate(i, b_, cur_, false);
                if (i < 3) {
                    estimate(i, a_, cur_ ^ 1, true);
                    estimate(i, b_, cur_, true);
                }
                mask(i, a_, cur_ ^ 1);
                mask(i, b_, cur_);
            }
            dispatch(
                403,
                size_.ceil_div(64, 64),
                { a_.refined[0], b_.refined[0], a_.secondary[0], b_.secondary[0] },
                { quality_ }
            );
        }
        void interpolate(float t, const Texture& target) noexcept override {
            cb_.t = t;
            constants(0, &cb_);
            dispatch(
                404,
                size_.ceil_div(16, 16),
                { color_[cur_ ^ 1],
                  color_[cur_],
                  a_.flow[0],
                  b_.flow[0],
                  a_.refined[0],
                  b_.refined[0],
                  a_.mask[0],
                  b_.mask[0],
                  a_.secondary[0],
                  b_.secondary[0],
                  quality_,
                  ui_mask_ },
                { target }
            );
        }
    };
} // namespace
std::unique_ptr<FrameGenerator>
make_four(ID3D11Device* device, const ShaderPack& pack, const GeneratorDesc& desc) {
    return std::make_unique<Four>(device, pack, desc);
}
} // namespace lsfg::detail
