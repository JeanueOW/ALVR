use super::{GL_TEXTURE_EXTERNAL_OES, GraphicsContext, ck};
use alvr_common::{
    anyhow::{Result, anyhow, ensure},
    glam::{IVec2, UVec2},
    warn,
};
use glow::{self as gl, HasContext};
use khronos_egl as egl;
use std::{cell::RefCell, collections::HashMap, ffi::c_void, rc::Rc};

const MAX_CACHED_EGL_IMAGES: usize = 16;

const CHECK_VIEW_SIZE: i32 = 32;
const CHECK_SIZE: IVec2 = IVec2::new(2 * CHECK_VIEW_SIZE, CHECK_VIEW_SIZE);
const CHECK_PIXELS: usize = (CHECK_SIZE.x * CHECK_SIZE.y) as usize;

// The shared EGL image helper aborts on pending GL errors, even in release builds.
fn check_gl(gl: &gl::Context) -> Result<()> {
    unsafe {
        let error = gl.get_error();
        if error != gl::NO_ERROR {
            while !matches!(gl.get_error(), gl::NO_ERROR | gl::CONTEXT_LOST) {}
            return Err(anyhow!("GL error {error:#x}"));
        }
    }
    Ok(())
}

struct Resources {
    context: Rc<GraphicsContext>,
    programs: Vec<gl::Program>,
    textures: Vec<gl::Texture>,
    framebuffers: Vec<gl::Framebuffer>,
}

impl Resources {
    fn new(context: Rc<GraphicsContext>) -> Self {
        Self {
            context,
            programs: vec![],
            textures: vec![],
            framebuffers: vec![],
        }
    }

    fn create_program(&mut self, fragment: &str, defines: &str) -> Result<gl::Program> {
        let gl = &self.context.gl_context;
        let (version, body) = fragment
            .split_once('\n')
            .ok_or_else(|| anyhow!("Missing shader body"))?;
        let fragment = format!("{version}\n{defines}\n{body}");
        unsafe {
            let program = gl.create_program().map_err(|e| anyhow!(e))?;
            self.programs.push(program);
            for (stage, source) in [
                (
                    gl::VERTEX_SHADER,
                    include_str!("../resources/staging_vertex.glsl"),
                ),
                (gl::FRAGMENT_SHADER, fragment.as_str()),
            ] {
                let shader = gl.create_shader(stage).map_err(|e| anyhow!(e))?;
                gl.shader_source(shader, source);
                gl.compile_shader(shader);
                if !gl.get_shader_compile_status(shader) {
                    let log = gl.get_shader_info_log(shader);
                    gl.delete_shader(shader);
                    return Err(anyhow!("Failed to compile shader {stage:#x}: {log}"));
                }
                gl.attach_shader(program, shader);
                gl.delete_shader(shader);
            }
            gl.link_program(program);
            ensure!(
                gl.get_program_link_status(program),
                "Failed to link program: {}",
                gl.get_program_info_log(program)
            );
            Ok(program)
        }
    }

    fn create_texture(&mut self) -> Result<gl::Texture> {
        let texture =
            unsafe { self.context.gl_context.create_texture() }.map_err(|e| anyhow!(e))?;
        self.textures.push(texture);
        Ok(texture)
    }

    fn create_framebuffer(&mut self, texture: gl::Texture) -> Result<gl::Framebuffer> {
        let gl = &self.context.gl_context;
        unsafe {
            let framebuffer = gl.create_framebuffer().map_err(|e| anyhow!(e))?;
            self.framebuffers.push(framebuffer);
            gl.bind_framebuffer(gl::DRAW_FRAMEBUFFER, Some(framebuffer));
            gl.framebuffer_texture_2d(
                gl::DRAW_FRAMEBUFFER,
                gl::COLOR_ATTACHMENT0,
                gl::TEXTURE_2D,
                Some(texture),
                0,
            );
            let status = gl.check_framebuffer_status(gl::DRAW_FRAMEBUFFER);
            gl.bind_framebuffer(gl::DRAW_FRAMEBUFFER, None);
            check_gl(gl)?;
            ensure!(
                status == gl::FRAMEBUFFER_COMPLETE,
                "Incomplete staging framebuffer: {status:#x}"
            );
            Ok(framebuffer)
        }
    }

    fn create_target(
        &mut self,
        size: IVec2,
        format: u32,
    ) -> Result<(gl::Texture, gl::Framebuffer)> {
        let texture = self.create_texture()?;
        let gl = &self.context.gl_context;
        unsafe {
            gl.bind_texture(gl::TEXTURE_2D, Some(texture));
            gl.tex_storage_2d(gl::TEXTURE_2D, 1, format, size.x, size.y);
            gl.tex_parameter_i32(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, gl::NEAREST as i32);
            gl.tex_parameter_i32(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, gl::NEAREST as i32);
            gl.tex_parameter_i32(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, gl::CLAMP_TO_EDGE as i32);
            gl.tex_parameter_i32(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, gl::CLAMP_TO_EDGE as i32);
            gl.bind_texture(gl::TEXTURE_2D, None);
        }
        check_gl(gl)?;
        Ok((texture, self.create_framebuffer(texture)?))
    }
}

impl Drop for Resources {
    fn drop(&mut self) {
        self.context.make_current();
        let gl = &self.context.gl_context;
        unsafe {
            for program in &self.programs {
                gl.delete_program(*program);
            }
            for framebuffer in &self.framebuffers {
                gl.delete_framebuffer(*framebuffer);
            }
            for texture in &self.textures {
                gl.delete_texture(*texture);
            }
        }
    }
}

fn uniform(gl: &gl::Context, program: gl::Program, name: &str) -> Result<gl::UniformLocation> {
    unsafe { gl.get_uniform_location(program, name) }
        .ok_or_else(|| anyhow!("Missing uniform {name}"))
}

fn set_external_filter(gl: &gl::Context, filter: u32) {
    unsafe {
        gl.tex_parameter_i32(
            GL_TEXTURE_EXTERNAL_OES,
            gl::TEXTURE_MIN_FILTER,
            filter as i32,
        );
        gl.tex_parameter_i32(
            GL_TEXTURE_EXTERNAL_OES,
            gl::TEXTURE_MAG_FILTER,
            filter as i32,
        );
    }
}

struct EyeProgram {
    program: gl::Program,
    view_idx: gl::UniformLocation,
}

impl EyeProgram {
    fn new(gl: &gl::Context, program: gl::Program) -> Result<Self> {
        Ok(Self {
            program,
            view_idx: uniform(gl, program, "view_idx")?,
        })
    }

    fn draw(&self, gl: &gl::Context, targets: [gl::Framebuffer; 2], size: IVec2) {
        unsafe {
            gl.use_program(Some(self.program));
            for (index, framebuffer) in targets.into_iter().enumerate() {
                let x = if targets[0] == targets[1] {
                    index as i32 * size.x
                } else {
                    0
                };
                gl.viewport(x, 0, size.x, size.y);
                gl.bind_framebuffer(gl::DRAW_FRAMEBUFFER, Some(framebuffer));
                gl.uniform_1_i32(Some(&self.view_idx), index as i32);
                gl.draw_arrays(gl::TRIANGLE_STRIP, 0, 4);
            }
        }
    }
}

struct YuvRenderer {
    resources: Resources,
    downsample: gl::Program,
    chroma_texture: gl::Texture,
    chroma_framebuffer: gl::Framebuffer,
    reconstruct: EyeProgram,
    reference: gl::Framebuffer,
    preview: gl::Framebuffer,
    frames: u32,
}

impl YuvRenderer {
    fn new(context: Rc<GraphicsContext>, size: IVec2, ten_bit: bool) -> Result<Self> {
        let gl = &context.gl_context;
        ensure!(
            gl.supported_extensions().contains("GL_EXT_YUV_target"),
            "GL_EXT_YUV_target unavailable"
        );
        ensure!(
            size.x % 2 == 0 && size.y % 2 == 0,
            "4:2:0 requires even eye dimensions ({size})"
        );
        let mut resources = Resources::new(Rc::clone(&context));
        let (defines, format) = if ten_bit {
            ("#define CODE_MAX 1023.0", gl::RGB10_A2)
        } else {
            ("#define CODE_MAX 255.0", gl::RGBA8)
        };
        let downsample =
            resources.create_program(include_str!("../resources/staging_chroma.glsl"), defines)?;
        let reconstruct =
            resources.create_program(include_str!("../resources/staging_yuv.glsl"), defines)?;
        unsafe {
            for program in [downsample, reconstruct] {
                gl.use_program(Some(program));
                gl.uniform_2_f32(
                    Some(&uniform(gl, program, "frame_size")?),
                    (size.x * 2) as f32,
                    size.y as f32,
                );
            }
            gl.uniform_1_i32(Some(&uniform(gl, reconstruct, "chroma")?), 1);
        }
        let (chroma_texture, chroma_framebuffer) =
            resources.create_target(IVec2::new(size.x, size.y / 2), format)?;
        let (_, reference) = resources.create_target(CHECK_SIZE, gl::RGBA8)?;
        let (_, preview) = resources.create_target(CHECK_SIZE, gl::RGBA8)?;

        Ok(Self {
            resources,
            downsample,
            chroma_texture,
            chroma_framebuffer,
            reconstruct: EyeProgram::new(gl, reconstruct)?,
            reference,
            preview,
            frames: 0,
        })
    }

    fn render(&mut self, staging: &StagingRenderer) -> Result<()> {
        let gl = &self.resources.context.gl_context;
        let size = staging.viewport_size;
        unsafe {
            if self.frames == 0 {
                set_external_filter(gl, gl::NEAREST);
            }
            gl.use_program(Some(self.downsample));
            gl.bind_framebuffer(gl::DRAW_FRAMEBUFFER, Some(self.chroma_framebuffer));
            gl.viewport(0, 0, size.x, size.y / 2);
            gl.draw_arrays(gl::TRIANGLE_STRIP, 0, 4);

            gl.active_texture(gl::TEXTURE1);
            gl.bind_sampler(1, None);
            gl.bind_texture(gl::TEXTURE_2D, Some(self.chroma_texture));
            self.reconstruct.draw(gl, staging.framebuffers, size);
            gl.bind_texture(gl::TEXTURE_2D, None);
            gl.active_texture(gl::TEXTURE0);
        }
        let next_frame = self.frames.saturating_add(1);
        let validate = self.frames == 0 || matches!(next_frame, 1 | 120 | 1200);
        if cfg!(debug_assertions) || validate {
            check_gl(gl)?;
        }
        self.frames = next_frame;
        if matches!(self.frames, 1 | 120 | 1200) {
            let difference = self.compare(staging)?;
            ensure!(
                difference <= 0.1,
                "frame {} RGB mean absolute difference {difference:.5} exceeds 0.1",
                self.frames
            );
        }
        Ok(())
    }

    fn compare(&self, staging: &StagingRenderer) -> Result<f32> {
        let gl = &self.resources.context.gl_context;
        let size = staging.viewport_size;
        let read = |framebuffer| {
            let mut pixels = [0u8; CHECK_PIXELS * 4];
            unsafe {
                gl.bind_framebuffer(gl::READ_FRAMEBUFFER, Some(framebuffer));
                gl.read_pixels(
                    0,
                    0,
                    CHECK_SIZE.x,
                    CHECK_SIZE.y,
                    gl::RGBA,
                    gl::UNSIGNED_BYTE,
                    gl::PixelPackData::Slice(Some(&mut pixels)),
                );
            }
            pixels
        };

        set_external_filter(gl, gl::LINEAR);
        staging
            .legacy
            .draw(gl, [self.reference; 2], IVec2::splat(CHECK_VIEW_SIZE));
        set_external_filter(gl, gl::NEAREST);
        unsafe {
            gl.bind_framebuffer(gl::DRAW_FRAMEBUFFER, Some(self.preview));
            for (index, framebuffer) in staging.framebuffers.into_iter().enumerate() {
                let x = index as i32 * CHECK_VIEW_SIZE;
                gl.bind_framebuffer(gl::READ_FRAMEBUFFER, Some(framebuffer));
                gl.blit_framebuffer(
                    0,
                    0,
                    size.x,
                    size.y,
                    x,
                    0,
                    x + CHECK_VIEW_SIZE,
                    CHECK_VIEW_SIZE,
                    gl::COLOR_BUFFER_BIT,
                    gl::NEAREST,
                );
            }

            // wgpu may leave a pixel pack buffer or padded rows bound after a copy.
            gl.bind_buffer(gl::PIXEL_PACK_BUFFER, None);
            gl.pixel_store_i32(gl::PACK_ROW_LENGTH, 0);
            gl.pixel_store_i32(gl::PACK_SKIP_ROWS, 0);
            gl.pixel_store_i32(gl::PACK_SKIP_PIXELS, 0);
        }
        let reference = read(self.reference);
        let preview = read(self.preview);
        check_gl(gl)?;
        let sum: u32 = reference
            .as_chunks::<4>()
            .0
            .iter()
            .zip(preview.as_chunks::<4>().0)
            .map(|(a, b)| (0..3).map(|i| u32::from(a[i].abs_diff(b[i]))).sum::<u32>())
            .sum();
        Ok(sum as f32 / (CHECK_PIXELS * 3 * 255) as f32)
    }
}

pub struct StagingRenderer {
    resources: Resources,
    legacy: EyeProgram,
    surface_texture: gl::Texture,
    framebuffers: [gl::Framebuffer; 2],
    viewport_size: IVec2,
    yuv: RefCell<Option<YuvRenderer>>,
    egl_images: RefCell<HashMap<usize, egl::EGLImage>>,
}

impl Drop for StagingRenderer {
    fn drop(&mut self) {
        self.clear_hardware_buffers();
    }
}

impl StagingRenderer {
    pub fn new(
        context: Rc<GraphicsContext>,
        staging_textures: [gl::Texture; 2],
        view_resolution: UVec2,
        fix_limited_range: bool,
        precise_chroma: bool,
        ten_bit: bool,
    ) -> Result<Self> {
        context.make_current();
        let gl = &context.gl_context;
        let viewport_size = view_resolution.as_ivec2();
        let mut resources = Resources::new(Rc::clone(&context));
        let defines = if fix_limited_range {
            "#define FIX_LIMITED_RANGE"
        } else {
            ""
        };
        let program = resources
            .create_program(include_str!("../resources/staging_fragment.glsl"), defines)
            .unwrap();
        let legacy = EyeProgram::new(gl, program).unwrap();
        let surface_texture = resources.create_texture()?;
        let framebuffers = [
            resources.create_framebuffer(staging_textures[0])?,
            resources.create_framebuffer(staging_textures[1])?,
        ];

        let yuv = if precise_chroma {
            unsafe { gl.active_texture(gl::TEXTURE0) };
            let renderer = YuvRenderer::new(Rc::clone(&context), viewport_size, ten_bit);
            unsafe { gl.use_program(None) };
            match check_gl(gl).and(renderer) {
                Ok(renderer) => Some(renderer),
                Err(error) => {
                    warn!("Precise chroma disabled: {error}");
                    None
                }
            }
        } else {
            None
        };

        Ok(Self {
            resources,
            legacy,
            surface_texture,
            framebuffers,
            viewport_size,
            yuv: RefCell::new(yuv),
            egl_images: RefCell::new(HashMap::with_capacity(MAX_CACHED_EGL_IMAGES)),
        })
    }

    pub fn precise_chroma_enabled(&self) -> bool {
        self.yuv.borrow().is_some()
    }

    pub fn evict_hardware_buffers(&self, buffers: &[*mut c_void]) {
        if buffers.is_empty() {
            return;
        }
        let mut cache = self.egl_images.borrow_mut();
        if cache.is_empty() {
            return;
        }
        let context = &self.resources.context;
        let mut made_current = false;
        for &ptr in buffers {
            if let Some(image) = cache.remove(&(ptr as usize)) {
                if !made_current {
                    context.make_current();
                    made_current = true;
                }
                unsafe { context.destroy_egl_image(image) };
            }
        }
    }

    pub fn clear_hardware_buffers(&self) {
        let mut cache = self.egl_images.borrow_mut();
        if cache.is_empty() {
            return;
        }
        let context = &self.resources.context;
        context.make_current();
        for (_, image) in cache.drain() {
            unsafe { context.destroy_egl_image(image) };
        }
    }

    pub fn render(&self, hardware_buffer: *mut c_void) {
        if hardware_buffer.is_null() {
            return;
        }
        let context = &self.resources.context;
        let gl = &context.gl_context;
        context.make_current();

        let image = {
            let mut cache = self.egl_images.borrow_mut();
            let key = hardware_buffer as usize;
            if let Some(&cached) = cache.get(&key) {
                cached
            } else {
                if cache.len() >= MAX_CACHED_EGL_IMAGES {
                    for (_, old_image) in cache.drain() {
                        unsafe { context.destroy_egl_image(old_image) };
                    }
                }
                let Some(created) =
                    (unsafe { context.create_ahardwarebuffer_image(hardware_buffer) })
                else {
                    return;
                };
                cache.insert(key, created);
                created
            }
        };

        unsafe {
            ck!(gl.active_texture(gl::TEXTURE0));
            ck!(gl.bind_sampler(0, None));
            context.bind_egl_image_to_external_texture(self.surface_texture, image);

            gl.disable(gl::SCISSOR_TEST);
            gl.disable(gl::STENCIL_TEST);
            gl.disable(gl::DEPTH_TEST);
            gl.disable(gl::BLEND);
            gl.disable(gl::CULL_FACE);

            let mut yuv = self.yuv.borrow_mut();
            if let Some(renderer) = yuv.as_mut()
                && let Err(error) = renderer.render(self)
            {
                warn!("Precise chroma disabled for this stream: {error}");
                *yuv = None;
                set_external_filter(gl, gl::LINEAR);
            }
            if yuv.is_none() {
                self.legacy.draw(gl, self.framebuffers, self.viewport_size);
            }

            gl.bind_texture(GL_TEXTURE_EXTERNAL_OES, None);
            gl.bind_framebuffer(gl::FRAMEBUFFER, None);
            gl.use_program(None);
        };
    }
}
