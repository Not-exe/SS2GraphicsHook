// ContextHook/Shaders.inl
// Shader compilation with an in-memory and on-disk cache (SS2ShaderCache).
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// Compiled shaders are kept in memory and on disk (SS2ShaderCache beside
// the INI), keyed by a hash of the source, entry point, target and macros.
// Compiling one of the larger effect shaders takes a quarter of a second or
// more on the render thread; after the first run it is a file read.
static uint64_t ShaderCacheKey(const char* source, const char* entry,
    const char* target, const D3D_SHADER_MACRO* macros)
{
    uint64_t hash = 1469598103934665603ull;
    const auto mix = [&](const char* text) {
        for (const char* p = text ? text : ""; *p; ++p)
        { hash ^= static_cast<unsigned char>(*p); hash *= 1099511628211ull; }
        hash ^= 0xffu; hash *= 1099511628211ull;
    };
    mix("SS2ShaderCache v1 O3");
    mix(source); mix(entry); mix(target);
    for (const D3D_SHADER_MACRO* m = macros; m && m->Name; ++m)
    { mix(m->Name); mix(m->Definition); }
    return hash;
}
static std::wstring ShaderCachePath(uint64_t key)
{
    std::wstring path = HookIniPath();
    const size_t slash = path.find_last_of(L"/\\");
    path = (slash == std::wstring::npos ? std::wstring() :
        path.substr(0, slash + 1)) + L"SS2ShaderCache";
    CreateDirectoryW(path.c_str(), nullptr);
    wchar_t name[40]{};
    swprintf_s(name, _countof(name), L"\\%016llx.dxbc",
        static_cast<unsigned long long>(key));
    return path + name;
}

static bool CompileHookShader(
    ID3D11Device* device,
    const char* source,
    const char* sourceName,
    const char* entry,
    const char* target,
    const D3D_SHADER_MACRO* macros,
    ID3DBlob** outBlob)
{
    if (!device || !source || !entry || !target || !outBlob)
        return false;

    *outBlob = nullptr;
    HitchProbe::Timer hitchCompile(HitchProbe::ShaderCompile);

    // The compiler stays loaded once found.
    static HMODULE compiler = nullptr;
    if (!compiler) compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler) compiler = LoadLibraryW(L"d3dcompiler_46.dll");
    if (!compiler) compiler = LoadLibraryW(L"d3dcompiler_43.dll");
    if (!compiler)
    {
        ContextLog("[SHADER] D3DCompiler not found");
        return false;
    }

    auto compileFn = reinterpret_cast<D3DCompileFn>(
        GetProcAddress(compiler, "D3DCompile"));
    using CreateBlobFn = HRESULT(WINAPI*)(SIZE_T, ID3DBlob**);
    auto createBlob = reinterpret_cast<CreateBlobFn>(
        GetProcAddress(compiler, "D3DCreateBlob"));

    if (!compileFn)
    {
        ContextLog("[SHADER] D3DCompile export not found");
        return false;
    }

    static std::mutex cacheLock;
    static std::unordered_map<uint64_t, ID3DBlob*> cache;
    const uint64_t key = ShaderCacheKey(source, entry, target, macros);
    {
        std::lock_guard<std::mutex> lock(cacheLock);
        const auto found = cache.find(key);
        if (found != cache.end())
        {
            found->second->AddRef();
            *outBlob = found->second;
            return true;
        }
    }
    const std::wstring cachePath = ShaderCachePath(key);
    if (createBlob)
    {
        // A cached file must at least look like compiled shader code.
        FILE* file = nullptr;
        if (_wfopen_s(&file, cachePath.c_str(), L"rb") == 0 && file)
        {
            std::fseek(file, 0, SEEK_END);
            const long size = std::ftell(file);
            std::fseek(file, 0, SEEK_SET);
            ID3DBlob* blob = nullptr;
            if (size > 32 && size < 16 * 1024 * 1024 &&
                SUCCEEDED(createBlob(static_cast<SIZE_T>(size), &blob)) && blob &&
                std::fread(blob->GetBufferPointer(), 1, static_cast<size_t>(size), file) ==
                    static_cast<size_t>(size) &&
                std::memcmp(blob->GetBufferPointer(), "DXBC", 4) == 0 &&
                // The container's own size field must match the file: a file
                // cut short (the game closed while writing it) is compiled
                // again rather than used.
                *reinterpret_cast<const uint32_t*>(
                    static_cast<const char*>(blob->GetBufferPointer()) + 24) ==
                    static_cast<uint32_t>(size))
            {
                *outBlob = blob;
                blob = nullptr;
            }
            if (blob) blob->Release();
            std::fclose(file);
        }
    }

    HRESULT hr = S_OK;
    if (!*outBlob)
    {
        ID3DBlob* errors = nullptr;
        hr = compileFn(
            source,
            std::strlen(source),
            sourceName,
            macros,
            nullptr,
            entry,
            target,
            D3DCOMPILE_OPTIMIZATION_LEVEL3,
            0,
            outBlob,
            &errors);

        if (FAILED(hr) || !*outBlob)
        {
            std::ostringstream ss;
            ss << "[SHADER] Compile failed"
               << " Source=" << sourceName
               << " Entry=" << entry
               << " Target=" << target
               << " HRESULT=0x" << std::hex
               << static_cast<unsigned long>(hr) << std::dec;
            if (errors && errors->GetBufferPointer())
                ss << " Error=" << static_cast<const char*>(errors->GetBufferPointer());
            ContextLog(ss.str());
        }
        else
        {
            FILE* file = nullptr;
            if (_wfopen_s(&file, cachePath.c_str(), L"wb") == 0 && file)
            {
                const size_t size = (*outBlob)->GetBufferSize();
                const bool written = std::fwrite((*outBlob)->GetBufferPointer(),
                    1, size, file) == size;
                std::fclose(file);
                if (!written) DeleteFileW(cachePath.c_str());
            }
        }
        if (errors) errors->Release();
    }
    if (SUCCEEDED(hr) && *outBlob)
    {
        std::lock_guard<std::mutex> lock(cacheLock);
        auto& slot = cache[key];
        if (!slot) { slot = *outBlob; slot->AddRef(); }
    }
    return SUCCEEDED(hr) && *outBlob;
}

// [Logging] DumpLightShaders=1 (read at startup): the game's shaders that
// read the per-object light list (structured buffers of 32-byte light
// records and 80-byte draw commands) are disassembled into SS2ShaderDump
// beside the INI, so the game's own light falloff can be read from its
// code instead of guessed. Pixel shaders reading 32-byte records are kept
// too, in case the lighting is done per pixel.
// Every game vertex shader: whether its outputs carry a normal the
// character mask can keep (MutantScreenShadows smooth normals).
void ContextHookOnVertexShaderCreated(ID3D11VertexShader* shader,
    const void* code, size_t length)
{
    MutantScreenShadows::NoteVertexShader(shader, code, length);
}

void ContextHookOnShaderCreated(const void* code, size_t length, bool pixel)
{
    static int enabled = -1;
    static std::mutex lock;
    if (enabled == 0 || !code || !length) return;
    std::lock_guard<std::mutex> guard(lock);
    if (enabled < 0)
        enabled = GetPrivateProfileIntW(L"Logging", L"DumpLightShaders", 0,
            HookIniPath().c_str()) != 0 ? 1 : 0;
    if (!enabled) return;
    static HMODULE compiler = nullptr;
    if (!compiler) compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!compiler) return;
    using DisassembleFn = HRESULT(WINAPI*)(const void*, SIZE_T, UINT,
        const char*, ID3DBlob**);
    auto disassemble = reinterpret_cast<DisassembleFn>(
        GetProcAddress(compiler, "D3DDisassemble"));
    if (!disassemble) return;
    ID3DBlob* text = nullptr;
    if (FAILED(disassemble(code, length, 0, nullptr, &text)) || !text) return;
    const std::string asmText(static_cast<const char*>(text->GetBufferPointer()),
        text->GetBufferSize());
    text->Release();
    const bool lightRecords =
        asmText.find("dcl_resource_structured t0, 32") != std::string::npos;
    const bool commands =
        asmText.find("dcl_resource_structured t1, 80") != std::string::npos;
    // Any structured buffer of 32-byte records (the light record size).
    bool anyRecords = lightRecords;
    for (size_t at = asmText.find("dcl_resource_structured");
         !anyRecords && at != std::string::npos;
         at = asmText.find("dcl_resource_structured", at + 1))
    {
        const size_t end = asmText.find('\n', at);
        const std::string line = asmText.substr(at, end == std::string::npos ?
            std::string::npos : end - at);
        anyRecords = line.find(", 32") != std::string::npos;
    }
    if (!(pixel ? anyRecords || lightRecords : (lightRecords && commands)))
        return;
    uint64_t hash = 1469598103934665603ull;
    const auto* bytes = static_cast<const unsigned char*>(code);
    for (size_t i = 0; i < length; ++i) { hash ^= bytes[i]; hash *= 1099511628211ull; }
    static std::unordered_set<uint64_t> written;
    if (!written.insert(hash).second || written.size() > 200) return;
    std::wstring folder = HookIniPath();
    const size_t slash = folder.find_last_of(L"\\/");
    folder = (slash == std::wstring::npos ? L"" : folder.substr(0, slash + 1)) +
        L"SS2ShaderDump";
    CreateDirectoryW(folder.c_str(), nullptr);
    wchar_t name[64];
    swprintf_s(name, L"\\%s_%016llX.asm", pixel ? L"PS" : L"VS",
        static_cast<unsigned long long>(hash));
    FILE* file = nullptr;
    if (_wfopen_s(&file, (folder + name).c_str(), L"wb") == 0 && file)
    {
        fwrite(asmText.data(), 1, asmText.size(), file);
        fclose(file);
    }
    char line[160];
    sprintf_s(line, "[SHADERDUMP] %s %016llX bytes=%zu lightRecords=%d commands=%d",
        pixel ? "PS" : "VS", static_cast<unsigned long long>(hash), length,
        lightRecords ? 1 : 0, commands ? 1 : 0);
    ContextLog(line);
}
