#include "pipeline.hpp"
namespace lsfg::detail {
namespace {
    template <bool Performance> class Three final : public Pipeline {
        static constexpr unsigned channels = Performance ? 2 : 4;
        static constexpr unsigned scratch = Performance ? 5 : 8;
        static constexpr unsigned offset = Performance ? 23 : 0;
        static constexpr auto rgba16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
        struct Level {
            Textures<channels> feat[3], a;
            Textures<scratch> b;
            Texture flow, refined, mask;
        } levels_[7];
        struct Constants {
            unsigned origin[2], first, first_short, advanced, hdr;
            float inverse, t, threshold, pad[3];
        } cb_[7] { };
        static_assert(sizeof(Constants) == 48);
        Layout3 layout_;
        Textures<7> pyramid_;
        Textures<6> ui_;

    public:
        Three(ID3D11Device* device, const ShaderPack& pack, const GeneratorDesc& desc)
            : Pipeline(device, pack, desc)
            , layout_(size_, desc.flow_scale) {
            if (layout_.flow.w > 16384 || layout_.flow.h > 16384)
                throw Status { E_INVALIDARG, "LSFG3 flow resolution exceeds D3D11 limits" };
            for (unsigned i = 0; i < 7; ++i)
                allocate(pyramid_[i], layout_.flow.down(i), DXGI_FORMAT_R8_UNORM);
            for (unsigned i = 0; i < layout_.levels; ++i) {
                auto& level = levels_[i];
                const auto size = layout_.q(i);
                for (auto& features : level.feat)
                    allocate(features, size);
                allocate(level.a, layout_.h(i));
                allocate(level.b, size);
                allocate(level.flow, size, rgba16);
                if (i < 3) {
                    allocate(level.refined, size, rgba16);
                    allocate(level.mask, size, rgba16);
                }
                auto& cb = cb_[i];
                cb.first = i == layout_.levels - 1;
                cb.first_short = i == 2;
                cb.advanced = desc.encoding == InputEncoding::ScRgbSdrRange;
                cb.hdr = desc.encoding == InputEncoding::ScRgbHdr;
                cb.inverse = 1 / layout_.scale;
                cb.threshold = desc.ui_threshold;
            }
            if (desc.ui_detection)
                for (unsigned i = 0; i < 6; ++i)
                    allocate(ui_[i], layout_.ui(i), DXGI_FORMAT_R8_UNORM);
        }
        Motion motion() const noexcept override {
            return { { levels_[0].flow.srv.Get(), levels_[0].refined.srv.Get(), nullptr, nullptr },
                     2.0f / layout_.scale,
                     true };
        }

    private:
        void activate() noexcept override {
            Pipeline::activate();
            for (unsigned i = 0; i < layout_.levels; ++i)
                constants(i, &cb_[i]);
        }
        void detect_ui() noexcept {
            const auto& level = levels_[0];
            Slots b = level.b;
            auto x = b.first(2), y = b.subspan(2, 2);
            auto q = layout_.q(0).ceil_div(8, 8);
            sampler(true);
            dispatch(
                275 + offset,
                q,
                { level.feat[(feature_ + 1) % 3],
                  level.feat[(feature_ + 2) % 3],
                  level.feat[feature_] },
                { x }
            );
            sampler(false);
            dispatch(276 + offset, q, { x }, { y });
            dispatch(277 + offset, q, { y }, { x });
            dispatch(278 + offset, q, { x }, { y });
            dispatch(279 + offset, layout_.q(0).ceil_div(32, 32), { y }, { ui_ });
        }
        void features(const Texture& input) noexcept override {
            constants(0);
            dispatch(254, size_.ceil_div(8, 8), { input }, { color_[cur_] });
            dispatch(255, layout_.flow.ceil_div(64, 64), { color_[cur_] }, { pyramid_ });
            for (unsigned i = layout_.levels; i--;) {
                constants(i);
                auto h = layout_.h(i).ceil_div(8, 8), q = layout_.q(i).ceil_div(8, 8);
                const auto& level = levels_[i];
                Slots a = level.a, b = level.b;
                dispatch(267 + offset, h, { pyramid_[i] }, { a.first(channels / 2) });
                dispatch(268 + offset, h, { a.first(channels / 2) }, { a.last(channels / 2) });
                dispatch(269 + offset, q, { a.last(channels / 2) }, { b.first(channels) });
                dispatch(270 + offset, q, { b.first(channels) }, { level.feat[feature_] });
            }
        }
        void prepare(const Texture& input) noexcept override {
            features(input);
            if (desc_.ui_detection)
                detect_ui();
        }
        void estimate(unsigned i, bool refine) noexcept {
            const auto& level = levels_[i];
            const auto& parent = refine ? (i < 2 ? levels_[i + 1].refined : empty_)
                                        : (i + 1 < layout_.levels ? levels_[i + 1].flow : empty_);
            const auto q = layout_.q(i).ceil_div(8, 8);
            Slots b = level.b;
            auto x = b.first(channels), y = b.last(channels);
            const unsigned first = (refine ? 263 : 259) + offset;
            sampler(true);
            dispatch(
                257 + offset,
                q,
                { level.feat[(feature_ + 2) % 3], level.feat[feature_], parent },
                { b.first(3) }
            );
            sampler(false);
            dispatch(first, q, { b.first(3) }, { y });
            dispatch(first + 1, q, { y }, { x });
            dispatch(first + 2, q, { x }, { y });
            dispatch(
                first + 3,
                q,
                { y, parent, ui_[std::min(i, 5u)] },
                { refine ? level.refined : level.flow }
            );
        }
        void mask(unsigned i) noexcept {
            const auto& level = levels_[i];
            const auto& parent = levels_[i + 1];
            const auto q = layout_.q(i).ceil_div(8, 8);
            Slots b = level.b;
            auto x = b.first(channels / 2), y = b.subspan(channels / 2, channels / 2);
            sampler(true);
            dispatch(
                258 + offset,
                q,
                { level.feat[(feature_ + 2) % 3],
                  level.feat[feature_],
                  parent.flow,
                  i < 2 ? parent.refined : empty_ },
                { x }
            );
            sampler(false);
            dispatch(271 + offset, q, { x }, { y });
            dispatch(272 + offset, q, { y }, { x });
            dispatch(273 + offset, q, { x }, { y });
            dispatch(274 + offset, q, { y, i < 2 ? parent.mask : empty_ }, { level.mask });
        }
        void interpolate(float t, const Texture& target) noexcept override {
            for (unsigned i = layout_.levels; i--;) {
                cb_[i].t = t;
                constants(i, &cb_[i]);
                estimate(i, false);
                if (i < 3) {
                    estimate(i, true);
                    mask(i);
                }
            }
            const auto& base = levels_[0];
            dispatch(
                256,
                size_.ceil_div(16, 16),
                { color_[cur_ ^ 1], color_[cur_], base.flow, base.refined, base.mask },
                { target }
            );
        }
    };
} // namespace
std::unique_ptr<FrameGenerator>
make_three(ID3D11Device* device, const ShaderPack& pack, const GeneratorDesc& desc) {
    if (desc.algorithm == Algorithm::Lsfg3Performance)
        return std::make_unique<Three<true>>(device, pack, desc);
    return std::make_unique<Three<false>>(device, pack, desc);
}
} // namespace lsfg::detail
