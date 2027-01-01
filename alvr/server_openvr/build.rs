use std::{env, path::PathBuf};

#[cfg(target_os = "windows")]
mod fxfg_shaders {
    use std::{
        ffi::{CString, c_char, c_void},
        fmt::Write as _,
        fs,
        path::Path,
        ptr, slice, thread,
    };

    const D3DCOMPILE_OPTIMIZATION_LEVEL3: u32 = 1 << 15;

    #[repr(C)]
    struct D3DShaderMacro {
        name: *const c_char,
        definition: *const c_char,
    }

    #[repr(C)]
    struct ID3DBlobVtbl {
        query_interface:
            unsafe extern "system" fn(*mut c_void, *const c_void, *mut *mut c_void) -> i32,
        add_ref: unsafe extern "system" fn(*mut c_void) -> u32,
        release: unsafe extern "system" fn(*mut c_void) -> u32,
        get_buffer_pointer: unsafe extern "system" fn(*mut c_void) -> *const u8,
        get_buffer_size: unsafe extern "system" fn(*mut c_void) -> usize,
    }

    #[repr(C)]
    struct ID3DBlob {
        vtbl: *const ID3DBlobVtbl,
    }

    #[link(name = "d3dcompiler")]
    unsafe extern "system" {
        fn D3DCompile(
            src_data: *const u8,
            src_data_size: usize,
            source_name: *const c_char,
            defines: *const D3DShaderMacro,
            include: *const c_void,
            entrypoint: *const c_char,
            target: *const c_char,
            flags1: u32,
            flags2: u32,
            code: *mut *mut ID3DBlob,
            error_msgs: *mut *mut ID3DBlob,
        ) -> i32;
    }

    // Must match fxshader::Pass in cpp/platform/win32/fxfg/shader_variants.h (embedded = true).
    const PASSES: &[(&str, &[(&str, &str)])] = &[
        ("luminance", &[]), // 0 Luma
        ("shrink", &[]),    // 1 Shrink
        ("estimate", &[]),  // 2 Estimate
        (
            "estimate",
            &[("FX_FLOW_COARSE", "1"), ("FX_PAIRED_COARSE", "1")],
        ), // 3 Coarse (paired)
        ("estimate", &[("FX_FINE_GRID", "1")]), // 4 Fine
        ("compose", &[]),   // 5 Compose
        ("compose", &[("FX_FLOW_ONLY", "1")]), // 6 Flow
        ("gather", &[]),    // 7 Gather
        (
            "composeAt",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_TIMED_PAIR", "1"),
            ],
        ), // 8 Timed (paired)
        ("estimate", &[("FX_SPARSE_GRID", "1")]), // 9 Sparse
        ("packRgb", &[("FX_FLOW_ONLY", "1"), ("FX_PACK_RGB", "1")]), // 10 Rgb
        (
            "packRgb",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_TIMED_PAIR", "1"),
                ("FX_PACK_RGB", "1"),
            ],
        ), // 11 RgbPair
        ("sprite", &[("FX_PIXEL_ART", "1")]), // 12 PixelArt
        (
            "estimate",
            &[
                ("FX_FLOW_COARSE", "1"),
                ("FX_PAIRED_COARSE", "1"),
                ("FX_WIDE_MOTION", "1"),
            ],
        ), // 13 WideMotion
        ("luminance", &[("FX_HALF_FLOW", "1")]), // 14 HalfLuma
        (
            "estimate",
            &[("FX_SPARSE_GRID", "1"), ("FX_HALF_REFINE", "1")],
        ), // 15 HalfRefine
        ("compose", &[("FX_FLOW_ONLY", "1"), ("FX_HALF_FLOW", "1")]), // 16 HalfFlow
        (
            "composeAt",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_TIMED_PAIR", "1"),
                ("FX_HALF_FLOW", "1"),
            ],
        ), // 17 HalfPair
        (
            "packRgb",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_PACK_RGB", "1"),
                ("FX_HALF_FLOW", "1"),
            ],
        ), // 18 HalfRgb
        (
            "packRgb",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_TIMED_PAIR", "1"),
                ("FX_PACK_RGB", "1"),
                ("FX_HALF_FLOW", "1"),
            ],
        ), // 19 HalfRgbPair
        ("composeAt", &[("FX_FLOW_ONLY", "1"), ("FX_TIMED", "1")]), // 20 SingleTime
        (
            "composeAt",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_HALF_FLOW", "1"),
            ],
        ), // 21 HalfSingleTime
        ("detectCut", &[]), // 22 DetectCut
        (
            "composeAt",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_CUSTOM_PHASES", "1"),
            ],
        ), // 23 PhaseSingle
        (
            "composeAt",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_CUSTOM_PHASES", "1"),
                ("FX_TIMED_PAIR", "1"),
            ],
        ), // 24 PhasePair
        (
            "composeAt",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_CUSTOM_PHASES", "1"),
                ("FX_HALF_FLOW", "1"),
            ],
        ), // 25 HalfPhaseSingle
        (
            "composeAt",
            &[
                ("FX_FLOW_ONLY", "1"),
                ("FX_TIMED", "1"),
                ("FX_CUSTOM_PHASES", "1"),
                ("FX_TIMED_PAIR", "1"),
                ("FX_HALF_FLOW", "1"),
            ],
        ), // 26 HalfPhasePair
    ];

    const HDR_PASSES: &[usize] = &[0, 6, 8, 14, 16, 17, 20, 21, 22, 23, 24, 25, 26];

    // Motion refinement passes used by gpu.cpp: (blob name, shader file, entry point).
    const REFINEMENT_PASSES: &[(&str, &str, &str)] = &[
        ("lineProfiles", "line_flow.hlsl", "lineProfiles"),
        ("lineConsensus", "line_flow.hlsl", "lineConsensus"),
        ("correctLines", "line_flow.hlsl", "correctLines"),
        ("ranked_search", "ranked_flow/search.hlsl", "main"),
        ("ranked_rank", "ranked_flow/rank.hlsl", "main"),
        ("ranked_confidence", "ranked_flow/confidence.hlsl", "main"),
        ("ranked_smooth", "ranked_flow/smooth.hlsl", "main"),
    ];

    fn compile_one(source: &[u8], entry: &str, defines: &[(&str, &str)]) -> Vec<u8> {
        let c_entry = CString::new(entry).unwrap();
        let c_target = CString::new("cs_5_0").unwrap();
        let c_defs: Vec<(CString, CString)> = defines
            .iter()
            .map(|(k, v)| (CString::new(*k).unwrap(), CString::new(*v).unwrap()))
            .collect();
        let mut macros: Vec<D3DShaderMacro> = c_defs
            .iter()
            .map(|(k, v)| D3DShaderMacro {
                name: k.as_ptr(),
                definition: v.as_ptr(),
            })
            .collect();
        macros.push(D3DShaderMacro {
            name: ptr::null(),
            definition: ptr::null(),
        });
        let mut code: *mut ID3DBlob = ptr::null_mut();
        let mut err: *mut ID3DBlob = ptr::null_mut();
        let hr = unsafe {
            D3DCompile(
                source.as_ptr(),
                source.len(),
                ptr::null(),
                macros.as_ptr(),
                ptr::null(),
                c_entry.as_ptr(),
                c_target.as_ptr(),
                D3DCOMPILE_OPTIMIZATION_LEVEL3,
                0,
                &mut code,
                &mut err,
            )
        };
        if hr < 0 || code.is_null() {
            let msg = if !err.is_null() {
                unsafe {
                    let vtbl = (*err).vtbl;
                    let ptr = ((*vtbl).get_buffer_pointer)(err.cast());
                    let len = ((*vtbl).get_buffer_size)(err.cast());
                    let s = String::from_utf8_lossy(slice::from_raw_parts(ptr, len)).into_owned();
                    ((*vtbl).release)(err.cast());
                    s
                }
            } else {
                format!("HRESULT=0x{:08x}", hr as u32)
            };
            panic!("Failed to compile FXFG shader pass `{entry}`: {msg}");
        }
        unsafe {
            if !err.is_null() {
                ((*(*err).vtbl).release)(err.cast());
            }
            let vtbl = (*code).vtbl;
            let ptr = ((*vtbl).get_buffer_pointer)(code.cast());
            let len = ((*vtbl).get_buffer_size)(code.cast());
            let bytes = slice::from_raw_parts(ptr, len).to_vec();
            ((*vtbl).release)(code.cast());
            bytes
        }
    }

    fn emit(out: &mut String, id: &str, bytes: &[u8]) {
        let _ = writeln!(out, "static constexpr unsigned char {id}[] = {{");
        for chunk in bytes.chunks(32) {
            for b in chunk {
                let _ = write!(out, "{b},");
            }
            out.push('\n');
        }
        out.push_str("};\n");
    }

    pub fn generate(out_dir: &Path) {
        let shader_dir = Path::new("cpp/platform/win32/fxfg/shaders");
        let midpoint_path = shader_dir.join("midpoint.hlsl");
        let balanced_path = shader_dir.join("balanced.hlsl");
        let out_path = out_dir.join("embedded_shaders.h");

        let mut deps = vec![midpoint_path.clone(), balanced_path.clone()];
        deps.extend(
            REFINEMENT_PASSES
                .iter()
                .map(|(_, file, _)| shader_dir.join(file)),
        );
        for dep in &deps {
            println!("cargo:rerun-if-changed={}", dep.display());
        }
        deps.push("build.rs".into());

        let up_to_date = (|| -> Option<bool> {
            let out_mtime = fs::metadata(&out_path).ok()?.modified().ok()?;
            for dep in &deps {
                if fs::metadata(dep).ok()?.modified().ok()? > out_mtime {
                    return Some(false);
                }
            }
            Some(true)
        })()
        .unwrap_or(false);
        if up_to_date {
            return;
        }

        let midpoint_raw = fs::read(&midpoint_path).expect("read midpoint.hlsl");
        let balanced_raw = fs::read(&balanced_path).expect("read balanced.hlsl");
        let refinement_raw: Vec<Vec<u8>> = REFINEMENT_PASSES
            .iter()
            .map(|(_, file, _)| fs::read(shader_dir.join(file)).expect(file))
            .collect();

        let mut perf_raw = b"#define FX_PERFORMANCE 1\n".to_vec();
        perf_raw.extend_from_slice(&midpoint_raw);

        let build_src = |raw: &[u8], hdr: bool| -> Vec<u8> {
            let mut s = Vec::with_capacity(raw.len() + 128);
            if hdr {
                s.extend_from_slice(b"#define FX_HDR 1\n#define FX_HDR_EDGES 1\n");
            }
            s.extend_from_slice(
                b"#define FX_RANKED_FLOW 1\n#define FX_PAN_SUPPORT 5u\n#define FX_AUTO_CUT 1\n",
            );
            s.extend_from_slice(raw);
            s
        };

        let std_sdr = build_src(&midpoint_raw, false);
        let std_hdr = build_src(&midpoint_raw, true);
        let perf_sdr = build_src(&perf_raw, false);
        let perf_hdr = build_src(&perf_raw, true);
        let mut half_bal = b"#define FX_HALF_FLOW 1\n".to_vec();
        half_bal.extend_from_slice(&balanced_raw);

        // Build all compilation jobs and execute in parallel across available CPU cores.
        let mut jobs: Vec<(String, &[u8], &str, &[(&str, &str)])> = Vec::with_capacity(89);
        for (prefix, sdr, hdr) in [
            ("standard", &std_sdr, &std_hdr),
            ("performance", &perf_sdr, &perf_hdr),
        ] {
            for (j, (entry, defs)) in PASSES.iter().enumerate() {
                jobs.push((format!("{prefix}{j}"), sdr.as_slice(), entry, defs));
            }
            for &j in HDR_PASSES {
                let (entry, defs) = PASSES[j];
                jobs.push((format!("{prefix}Hdr{j}"), hdr.as_slice(), entry, defs));
            }
        }
        jobs.push((
            "balancedLuma".into(),
            balanced_raw.as_slice(),
            "luminance",
            &[],
        ));
        jobs.push((
            "compactHalfLuma".into(),
            half_bal.as_slice(),
            "luminance",
            &[],
        ));
        for ((name, _, entry), raw) in REFINEMENT_PASSES.iter().zip(&refinement_raw) {
            jobs.push((name.to_string(), raw.as_slice(), entry, &[]));
        }

        let workers = thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4)
            .min(jobs.len());
        let chunk_size = jobs.len().div_ceil(workers);
        let compiled: Vec<(String, Vec<u8>)> = thread::scope(|scope| {
            let handles: Vec<_> = jobs
                .chunks(chunk_size)
                .map(|chunk| {
                    scope.spawn(move || {
                        chunk
                            .iter()
                            .map(|(name, src, entry, defs)| {
                                (name.clone(), compile_one(src, entry, defs))
                            })
                            .collect::<Vec<_>>()
                    })
                })
                .collect();
            handles
                .into_iter()
                .flat_map(|h| h.join().expect("shader compiler thread panicked"))
                .collect()
        });

        let mut out = String::with_capacity(4 * 1024 * 1024);
        out.push_str("namespace fxshader {\n");
        out.push_str("#define FX_EMBED_RANKED_FLOW 1\n");
        emit(&mut out, "standardSource", &midpoint_raw);
        emit(&mut out, "performanceSource", &perf_raw);
        for (name, bytes) in &compiled {
            if name == "balancedLuma" {
                out.push_str("#define FX_EMBED_BALANCED 1\n");
            } else if name == "compactHalfLuma" {
                out.push_str("#define FX_EMBED_COMPACT_HALF 1\n");
            }
            emit(&mut out, name, bytes);
        }
        for prefix in ["standard", "performance"] {
            let _ = writeln!(
                out,
                "static constexpr Bundle {prefix} = {{{{{prefix}Source, sizeof({prefix}Source)}}, {{"
            );
            for j in 0..PASSES.len() {
                let _ = writeln!(out, "{{{prefix}{j}, sizeof({prefix}{j})}},");
            }
            out.push_str("}, {\n");
            for j in 0..PASSES.len() {
                if HDR_PASSES.contains(&j) {
                    let _ = writeln!(out, "{{{prefix}Hdr{j}, sizeof({prefix}Hdr{j})}},");
                } else {
                    out.push_str("{nullptr, 0},\n");
                }
            }
            out.push_str("}};\n");
        }
        out.push_str("}\n");
        fs::write(&out_path, out).expect("write embedded_shaders.h");
    }
}

fn get_vulkan_headers_path() -> PathBuf {
    alvr_filesystem::deps_dir()
        .join(if cfg!(target_os = "linux") {
            "linux"
        } else {
            "windows"
        })
        .join("vulkan-headers/include")
}

fn get_ffmpeg_path() -> PathBuf {
    let ffmpeg_path = alvr_filesystem::deps_dir()
        .join(if cfg!(target_os = "linux") {
            "linux"
        } else {
            "windows"
        })
        .join("ffmpeg");

    if cfg!(target_os = "linux") {
        ffmpeg_path.join("alvr_build")
    } else {
        ffmpeg_path
    }
}

#[cfg(all(target_os = "linux", feature = "gpl"))]
fn get_linux_x264_path() -> PathBuf {
    alvr_filesystem::deps_dir().join("linux/x264/alvr_build")
}

fn main() {
    let platform_name = env::var("CARGO_CFG_TARGET_OS").unwrap();
    let out_dir = PathBuf::from(env::var("OUT_DIR").unwrap());

    let platform_subpath = match platform_name.as_str() {
        "windows" => "cpp/platform/win32",
        "linux" => "cpp/platform/linux",
        "macos" => "cpp/platform/macos",
        _ => panic!(),
    };

    let common_iter = walkdir::WalkDir::new("cpp")
        .into_iter()
        .filter_entry(|entry| {
            entry.file_name() != "tools"
                && entry.file_name() != "platform"
                && (platform_name != "macos" || entry.file_name() != "amf")
                && (platform_name != "linux" || entry.file_name() != "amf")
        });

    let platform_iter = walkdir::WalkDir::new(platform_subpath).into_iter();

    let cpp_paths = common_iter
        .chain(platform_iter)
        .filter_map(|maybe_entry| maybe_entry.ok())
        .map(|entry| entry.into_path())
        .collect::<Vec<_>>();

    let source_files_paths = cpp_paths.iter().filter(|path| {
        path.extension()
            .filter(|ext| {
                let ext_str = ext.to_string_lossy();
                ext_str == "c" || ext_str == "cpp"
            })
            .is_some()
    });

    let mut build = cc::Build::new();
    build
        .cpp(true)
        .std(if platform_name == "windows" {
            "c++20"
        } else {
            "c++17"
        })
        .files(source_files_paths)
        .include(alvr_filesystem::workspace_dir().join("openvr/headers"))
        .include("cpp");

    if platform_name == "windows" {
        build
            .debug(false) // This is because we cannot link to msvcrtd (see below)
            .flag("/permissive-")
            .define("NOMINMAX", None)
            .define("_WINSOCKAPI_", None)
            .define("_MBCS", None)
            .define("_MT", None);
    } else if platform_name == "macos" {
        build.define("__APPLE__", None);
    }

    #[cfg(debug_assertions)]
    build.define("ALVR_DEBUG_LOG", None);

    let gpl_or_linux = cfg!(feature = "gpl") || cfg!(target_os = "linux");

    if gpl_or_linux {
        let ffmpeg_path = get_ffmpeg_path();

        assert!(ffmpeg_path.join("include").exists());

        let vulkan_headers = get_vulkan_headers_path();
        assert!(vulkan_headers.exists());
        build.include(vulkan_headers);

        build.include(ffmpeg_path.join("include"));
    }

    #[cfg(all(target_os = "linux", feature = "gpl"))]
    {
        let x264_path = get_linux_x264_path();

        assert!(x264_path.join("include").exists());
        build.include(x264_path.join("include"));
    }

    #[cfg(feature = "gpl")]
    build.define("ALVR_GPL", None);

    #[cfg(target_os = "windows")]
    {
        fxfg_shaders::generate(&out_dir);
        build
            .include(&out_dir)
            .define("FRAYXEL_STATIC", None)
            .define("FX_AUTO_PAN", None)
            .define("FX_EMBED_SHADERS", None)
            .define("FX_LINE_FLOW", None)
            .define("FX_OPTIONAL_COMPILER", None);

        let vpl_path = alvr_filesystem::deps_dir().join("windows/libvpl/alvr_build");
        let vpl_include_path = vpl_path.join("include");
        let vpl_lib_path = vpl_path.join("lib");

        println!(
            "cargo:rustc-link-search=native={}",
            vpl_lib_path.to_string_lossy()
        );

        build.define("ONEVPL_EXPERIMENTAL", None);
        build.include(vpl_include_path);
        println!("cargo:rustc-link-lib=vpl");
        println!("cargo:rustc-link-lib=d3dcompiler");
        println!("cargo:rustc-link-lib=dxguid");
    }

    build.compile("bindings");

    #[cfg(all(target_os = "linux", feature = "gpl"))]
    {
        let x264_path = get_linux_x264_path();
        let x264_lib_path = x264_path.join("lib");

        println!(
            "cargo:rustc-link-search=native={}",
            x264_lib_path.to_string_lossy()
        );

        let x264_pkg_path = x264_lib_path.join("pkgconfig");
        assert!(x264_pkg_path.exists());

        let x264_pkg_path = x264_pkg_path.to_string_lossy().to_string();
        unsafe {
            env::set_var(
                "PKG_CONFIG_PATH",
                env::var("PKG_CONFIG_PATH").map_or(x264_pkg_path.clone(), |old| {
                    format!("{x264_pkg_path}:{old}")
                }),
            )
        };
        println!("cargo:rustc-link-lib=static=x264");

        pkg_config::Config::new()
            .statik(true)
            .probe("x264")
            .unwrap();
    }

    // ffmpeg
    if gpl_or_linux {
        let ffmpeg_path = get_ffmpeg_path();
        let ffmpeg_lib_path = ffmpeg_path.join("lib");

        assert!(ffmpeg_lib_path.exists());

        println!(
            "cargo:rustc-link-search=native={}",
            ffmpeg_lib_path.to_string_lossy()
        );

        #[cfg(target_os = "linux")]
        {
            let ffmpeg_pkg_path = ffmpeg_lib_path.join("pkgconfig");
            assert!(ffmpeg_pkg_path.exists());

            let ffmpeg_pkg_path = ffmpeg_pkg_path.to_string_lossy().to_string();
            unsafe {
                env::set_var(
                    "PKG_CONFIG_PATH",
                    env::var("PKG_CONFIG_PATH").map_or(ffmpeg_pkg_path.clone(), |old| {
                        format!("{ffmpeg_pkg_path}:{old}")
                    }),
                )
            };

            let pkg = pkg_config::Config::new().statik(true).to_owned();

            for lib in ["libavutil", "libavfilter", "libavcodec"] {
                pkg.probe(lib).unwrap();
            }
        }
        #[cfg(windows)]
        for lib in ["avutil", "avfilter", "avcodec", "swscale"] {
            println!("cargo:rustc-link-lib={lib}");
        }
    }

    bindgen::builder()
        .clang_arg("-xc++")
        .header("cpp/alvr_server/bindings.h")
        .derive_default(true)
        .generate()
        .unwrap()
        .write_to_file(out_dir.join("bindings.rs"))
        .unwrap();

    if platform_name == "linux" {
        println!(
            "cargo:rustc-link-search=native={}",
            alvr_filesystem::workspace_dir()
                .join("openvr/lib/linux64")
                .to_string_lossy()
        );
        println!("cargo:rustc-link-lib=openvr_api");
    } else if platform_name == "windows" {
        println!(
            "cargo:rustc-link-search=native={}",
            alvr_filesystem::workspace_dir()
                .join("openvr/lib/win64")
                .to_string_lossy()
        );
        println!("cargo:rustc-link-lib=openvr_api");
    }

    #[cfg(target_os = "linux")]
    {
        pkg_config::Config::new().probe("vulkan").unwrap();

        #[cfg(not(feature = "gpl"))]
        {
            pkg_config::Config::new().probe("x264").unwrap();
        }

        // fail build if there are undefined symbols in final library
        println!("cargo:rustc-cdylib-link-arg=-Wl,--no-undefined");
    }

    for path in cpp_paths {
        println!("cargo:rerun-if-changed={}", path.to_string_lossy());
    }

    for path in walkdir::WalkDir::new(alvr_filesystem::workspace_dir().join("openvr/headers"))
        .into_iter()
        .filter_map(|e| e.ok())
        .map(|e| e.into_path())
    {
        println!("cargo:rerun-if-changed={}", path.to_string_lossy());
    }
}
