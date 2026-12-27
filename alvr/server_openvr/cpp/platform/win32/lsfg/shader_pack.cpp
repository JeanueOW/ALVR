#include "core.hpp"
#include <d3d11shader.h>
#include <d3dcompiler.h>

namespace lsfg {
namespace fs = std::filesystem;
namespace {
    struct Binding {
        unsigned x, y, srv, uav;
        bool cb = false;
    };
    constexpr Binding expected(unsigned id) {
        if (id >= 280 && id <= 302) {
            switch (id) {
            case 280:
                return { 8, 8, 5, 3, true };
            case 281:
                return { 8, 8, 6, 1, true };
            case 282:
            case 286:
                return { 8, 8, 3, 2 };
            case 283:
            case 284:
            case 287:
            case 288:
            case 293:
                return { 8, 8, 2, 2 };
            case 285:
            case 289:
                return { 8, 8, 4, 1, true };
            case 290:
            case 291:
            case 294:
            case 295:
            case 296:
                return { 8, 8, 1, 1 };
            case 292:
                return { 8, 8, 1, 2 };
            case 297:
                return { 8, 8, 2, 1, true };
            case 298:
                return { 8, 8, 6, 2 };
            default:
                id -= 23;
            }
        }
        switch (id) {
        case 254:
            return { 8, 8, 1, 1, true };
        case 255:
            return { 32, 32, 1, 7, true };
        case 256:
            return { 16, 16, 5, 1, true };
        case 257:
            return { 8, 8, 9, 3, true };
        case 258:
            return { 8, 8, 10, 2, true };
        case 259:
        case 263:
            return { 8, 8, 3, 4 };
        case 260:
        case 261:
        case 264:
        case 265:
        case 270:
        case 421:
            return { 8, 8, 4, 4 };
        case 262:
        case 266:
            return { 8, 8, 6, 1, true };
        case 267:
        case 416:
            return { 8, 8, 1, 2 };
        case 269:
        case 419:
            return { 8, 8, 2, 4 };
        case 274:
            return { 8, 8, 3, 1, true };
        case 275:
            return { 8, 8, 12, 2 };
        case 279:
            return { 32, 32, 2, 6, true };
        case 401:
            return { 32, 32, 1, 8, true };
        case 402:
            return { 8, 8, 1, 3 };
        case 403:
            return { 16, 16, 4, 2 };
        case 404:
            return { 16, 16, 13, 1, true };
        case 405:
            return { 8, 4, 9, 3 };
        case 406:
            return { 8, 4, 3, 4 };
        case 407:
        case 408:
        case 409:
        case 412:
        case 413:
        case 414:
        case 432:
            return { 8, 4, 4, 4 };
        case 410:
        case 415:
            return { 8, 4, 5, 1 };
        case 411:
            return { 8, 4, 9, 4 };
        case 418:
        case 427:
            return { 8, 8, 4, 2 };
        case 420:
            return { 8, 8, 6, 4 };
        case 422:
            return { 8, 4, 10, 2 };
        case 423:
        case 424:
        case 425:
            return { 8, 4, 2, 2 };
        case 426:
            return { 8, 4, 4, 2 };
        case 428:
            return { 8, 8, 3, 2 };
        default:
            return { 8, 8, 2, 2 };
        }
    }

    bool matches(const void* bytes, size_t size, Binding spec) {
        ComPtr<ID3D11ShaderReflection> reflection;
        if (FAILED(D3DReflect(bytes, size, IID_PPV_ARGS(&reflection))))
            return false;
        D3D11_SHADER_DESC desc { };
        if (FAILED(reflection->GetDesc(&desc))
            || D3D11_SHVER_GET_TYPE(desc.Version) != D3D11_SHVER_COMPUTE_SHADER
            || D3D11_SHVER_GET_MAJOR(desc.Version) != 5 || D3D11_SHVER_GET_MINOR(desc.Version) != 0)
            return false;
        UINT x, y, z;
        reflection->GetThreadGroupSize(&x, &y, &z);
        if (x != spec.x || y != spec.y || z != 1)
            return false;
        UINT srv = 0, uav = 0, cb = 0, samplers = 0;
        for (UINT i = 0; i < desc.BoundResources; ++i) {
            D3D11_SHADER_INPUT_BIND_DESC b { };
            if (FAILED(reflection->GetResourceBindingDesc(i, &b)) || b.BindCount != 1
                || b.BindPoint >= 16)
                return false;
            UINT bit = 1u << b.BindPoint;
            UINT* mask = nullptr;
            switch (b.Type) {
            case D3D_SIT_TEXTURE:
                mask = &srv;
                break;
            case D3D_SIT_UAV_RWTYPED:
                mask = &uav;
                break;
            case D3D_SIT_CBUFFER:
                mask = &cb;
                break;
            case D3D_SIT_SAMPLER:
                if (b.BindPoint > 1)
                    return false;
                mask = &samplers;
                break;
            default:
                return false;
            }
            if (*mask & bit)
                return false;
            *mask |= bit;
        }
        return srv == (1u << spec.srv) - 1 && uav == (1u << spec.uav) - 1
            && cb == static_cast<UINT>(spec.cb);
    }

    constexpr unsigned index_of(unsigned id) { return id < 401 ? id - 254 : id - 401 + 49; }
} // namespace

Status ShaderPack::load(const fs::path& path) noexcept try {
    code_ = { };
    std::error_code ec;
    if (!fs::is_regular_file(path, ec))
        return { HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND),
                 "Lossless.dll was not found. Install Lossless Scaling through Steam or set its "
                 "path in Video > Frame generation." };
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> module(
        LoadLibraryExW(
            fs::absolute(path).c_str(),
            nullptr,
            LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE
        ),
        FreeLibrary
    );
    if (!module)
        return { HRESULT_FROM_WIN32(GetLastError()), "Lossless.dll is not a valid DLL file" };
    decltype(code_) loaded;
    for (unsigned i = 0; i < loaded.size(); ++i) {
        unsigned id = i < 49 ? 254 + i : 401 + (i - 49);
        HRSRC resource = FindResourceW(module.get(), MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10));
        if (!resource)
            return { HRESULT_FROM_WIN32(ERROR_RESOURCE_NAME_NOT_FOUND),
                     "Lossless.dll lacks LSFG shaders",
                     id };
        const DWORD size = SizeofResource(module.get(), resource);
        const auto handle = LoadResource(module.get(), resource);
        const auto* bytes
            = handle ? static_cast<const unsigned char*>(LockResource(handle)) : nullptr;
        if (!bytes || !size)
            return { E_FAIL, "Cannot read Lossless.dll", id };
        loaded[i].assign(bytes, bytes + size);
    }
    module.reset();
    for (unsigned i = 0; i < loaded.size(); ++i) {
        unsigned id = i < 49 ? 254 + i : 401 + (i - 49);
        if (!matches(loaded[i].data(), loaded[i].size(), expected(id)))
            return {
                E_INVALIDARG,
                "Unknown shaders in Lossless.dll. This version of Lossless Scaling is unsupported",
                id
            };
    }
    code_ = std::move(loaded);
    return { };
} catch (...) {
    return { E_FAIL, "Cannot read Lossless.dll" };
}

Status ShaderPack::create_shader(
    ID3D11Device* device, unsigned id, ID3D11ComputeShader** shader
) const noexcept {
    if (!device || !shader || !((id >= 254 && id <= 302) || (id >= 401 && id <= 432)))
        return { E_INVALIDARG, "Invalid shader request", id };
    const auto& bytes = code_[index_of(id)];
    if (bytes.empty())
        return { E_FAIL, "Shader pack not loaded", id };
    const auto hr = device->CreateComputeShader(bytes.data(), bytes.size(), nullptr, shader);
    if (FAILED(hr))
        return { hr, "CreateComputeShader failed", id };
    return { };
}
} // namespace lsfg
