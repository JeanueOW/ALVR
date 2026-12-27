static FRAME_GENERATION_WARP_CSO: &[u8] =
    include_bytes!("../cpp/platform/win32/FrameGenerationWarp.cso");
static FRAME_GENERATION_MOTION_CSO: &[u8] =
    include_bytes!("../cpp/platform/win32/FrameGenerationMotion.cso");
static FRAME_GENERATION_COMPOSE_CSO: &[u8] =
    include_bytes!("../cpp/platform/win32/FrameGenerationCompose.cso");
static FRAME_RENDER_VS_CSO: &[u8] = include_bytes!("../cpp/platform/win32/FrameRenderVS.cso");
static FRAME_RENDER_PS_CSO: &[u8] = include_bytes!("../cpp/platform/win32/FrameRenderPS.cso");
static QUAD_SHADER_CSO: &[u8] = include_bytes!("../cpp/platform/win32/QuadVertexShader.cso");
static COMPRESS_AXIS_ALIGNED_CSO: &[u8] =
    include_bytes!("../cpp/platform/win32/CompressAxisAlignedPixelShader.cso");
static COLOR_CORRECTION_CSO: &[u8] =
    include_bytes!("../cpp/platform/win32/ColorCorrectionPixelShader.cso");
static RGBTOYUV420_Y_CSO: &[u8] = include_bytes!("../cpp/platform/win32/rgbtoyuv420Y.cso");
static RGBTOYUV420_UV_CSO: &[u8] = include_bytes!("../cpp/platform/win32/rgbtoyuv420UV.cso");
static RGBTOYUV420_STATS_CSO: &[u8] = include_bytes!("../cpp/platform/win32/rgbtoyuv420Stats.cso");
static RGBTOYUV420_REFINE_CSO: &[u8] =
    include_bytes!("../cpp/platform/win32/rgbtoyuv420Refine.cso");

static QUAD_SHADER_COMP_SPV: &[u8] = include_bytes!("../cpp/platform/linux/shader/quad.comp.spv");
static COLOR_SHADER_COMP_SPV: &[u8] = include_bytes!("../cpp/platform/linux/shader/color.comp.spv");
static FFR_SHADER_COMP_SPV: &[u8] = include_bytes!("../cpp/platform/linux/shader/ffr.comp.spv");
static RGBTOYUV420_SHADER_COMP_SPV: &[u8] =
    include_bytes!("../cpp/platform/linux/shader/rgbtoyuv420.comp.spv");

pub fn initialize_shaders() {
    unsafe {
        crate::FRAME_GENERATION_WARP_CSO_PTR = FRAME_GENERATION_WARP_CSO.as_ptr();
        crate::FRAME_GENERATION_WARP_CSO_LEN = FRAME_GENERATION_WARP_CSO.len() as _;
        crate::FRAME_GENERATION_MOTION_CSO_PTR = FRAME_GENERATION_MOTION_CSO.as_ptr();
        crate::FRAME_GENERATION_MOTION_CSO_LEN = FRAME_GENERATION_MOTION_CSO.len() as _;
        crate::FRAME_GENERATION_COMPOSE_CSO_PTR = FRAME_GENERATION_COMPOSE_CSO.as_ptr();
        crate::FRAME_GENERATION_COMPOSE_CSO_LEN = FRAME_GENERATION_COMPOSE_CSO.len() as _;
        crate::FRAME_RENDER_VS_CSO_PTR = FRAME_RENDER_VS_CSO.as_ptr();
        crate::FRAME_RENDER_VS_CSO_LEN = FRAME_RENDER_VS_CSO.len() as _;
        crate::FRAME_RENDER_PS_CSO_PTR = FRAME_RENDER_PS_CSO.as_ptr();
        crate::FRAME_RENDER_PS_CSO_LEN = FRAME_RENDER_PS_CSO.len() as _;
        crate::QUAD_SHADER_CSO_PTR = QUAD_SHADER_CSO.as_ptr();
        crate::QUAD_SHADER_CSO_LEN = QUAD_SHADER_CSO.len() as _;
        crate::COMPRESS_AXIS_ALIGNED_CSO_PTR = COMPRESS_AXIS_ALIGNED_CSO.as_ptr();
        crate::COMPRESS_AXIS_ALIGNED_CSO_LEN = COMPRESS_AXIS_ALIGNED_CSO.len() as _;
        crate::COLOR_CORRECTION_CSO_PTR = COLOR_CORRECTION_CSO.as_ptr();
        crate::COLOR_CORRECTION_CSO_LEN = COLOR_CORRECTION_CSO.len() as _;
        crate::RGBTOYUV420_Y_CSO_PTR = RGBTOYUV420_Y_CSO.as_ptr();
        crate::RGBTOYUV420_Y_CSO_LEN = RGBTOYUV420_Y_CSO.len() as _;
        crate::RGBTOYUV420_UV_CSO_PTR = RGBTOYUV420_UV_CSO.as_ptr();
        crate::RGBTOYUV420_UV_CSO_LEN = RGBTOYUV420_UV_CSO.len() as _;
        crate::RGBTOYUV420_STATS_CSO_PTR = RGBTOYUV420_STATS_CSO.as_ptr();
        crate::RGBTOYUV420_STATS_CSO_LEN = RGBTOYUV420_STATS_CSO.len() as _;
        crate::RGBTOYUV420_REFINE_CSO_PTR = RGBTOYUV420_REFINE_CSO.as_ptr();
        crate::RGBTOYUV420_REFINE_CSO_LEN = RGBTOYUV420_REFINE_CSO.len() as _;
        crate::QUAD_SHADER_COMP_SPV_PTR = QUAD_SHADER_COMP_SPV.as_ptr();
        crate::QUAD_SHADER_COMP_SPV_LEN = QUAD_SHADER_COMP_SPV.len() as _;
        crate::COLOR_SHADER_COMP_SPV_PTR = COLOR_SHADER_COMP_SPV.as_ptr();
        crate::COLOR_SHADER_COMP_SPV_LEN = COLOR_SHADER_COMP_SPV.len() as _;
        crate::FFR_SHADER_COMP_SPV_PTR = FFR_SHADER_COMP_SPV.as_ptr();
        crate::FFR_SHADER_COMP_SPV_LEN = FFR_SHADER_COMP_SPV.len() as _;
        crate::RGBTOYUV420_SHADER_COMP_SPV_PTR = RGBTOYUV420_SHADER_COMP_SPV.as_ptr();
        crate::RGBTOYUV420_SHADER_COMP_SPV_LEN = RGBTOYUV420_SHADER_COMP_SPV.len() as _;
    }
}
