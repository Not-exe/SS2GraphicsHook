// ContextHook/Profiling.inl
// [Logging] HitchLog (SS2Hitch.log: where a stutter frame's time went) and
// GpuProfile (SS2GpuProfile.log: GPU time per stage of the frame).
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

// ---------------------------------------------------------
// Hitch probe ([Logging] HitchLog=1)
// ---------------------------------------------------------
// Times the hook's main entry points each frame. When a frame takes far
// longer than the recent average, one line goes to SS2Hitch.log beside the
// INI with where the time went, so a stutter can be attributed to the hook,
// to the game's own calls passing through it, or to neither. Independent of
// the main log, which is too heavy to leave on while looking for stutter.
namespace HitchProbe
{
// Hooked calls first (the game's calls passing through the hook), then the
// hook's own passes, which run inside one of those calls.
enum Scope { MapCall, UnmapCall, DrawIndexedCall, DrawCall, UpdateCall,
    CopyCall, ShaderBindCall, TargetCall, OtherCall, PresentHook,
    PresentCall, CreateShader,
    CreateTexture, ShaderCompile, ActorCapture, ActorComposite,
    GlobalIllumination, ItemShadows, Upscale, GetDataCall, FlushCall,
    CreateOther, ScopeCount };
static const char* const kNames[ScopeCount] = { "Map", "Unmap",
    "DrawIndexed", "Draw", "UpdateSubresource", "Copy",
    "PSSetShaderResources", "OMSetRenderTargets", "OtherHooks",
    "PresentHookWork", "Present",
    "CreateShader", "CreateTexture", "HookShaderCompile", "ActorCapture",
    "ActorComposite", "GI", "ItemShadows", "Upscale",
    "GetData(GPU wait)", "Flush", "CreateBuffer/View/Layout" };
static LONGLONG ticks[ScopeCount]{};
static UINT calls[ScopeCount]{};
// Time on other threads (the game's loader creating shaders and textures
// in the background does not hold up a frame).
static std::atomic<LONGLONG> otherTicks[ScopeCount]{};
static std::atomic<UINT> otherCalls[ScopeCount]{};
// Time in the outermost timed call only, so nested passes are not counted
// twice when working out what is left over.
static LONGLONG outerTicks = 0;
static thread_local int depth = 0;
static std::atomic<DWORD> renderThread{ 0 };
static bool Enabled()
{
    static const bool enabled = GetPrivateProfileIntW(L"Logging",
        L"HitchLog", 0, HookIniPath().c_str()) != 0;
    return enabled;
}
static LONGLONG Now()
{
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}
static LONGLONG Begin()
{
    if (!Enabled()) return 0;
    ++depth;
    return Now();
}
static void End(Scope scope, LONGLONG start)
{
    if (!start) return;
    const LONGLONG elapsed = Now() - start;
    const bool outer = --depth == 0;
    const DWORD rt = renderThread.load(std::memory_order_relaxed);
    if (rt && GetCurrentThreadId() != rt)
    {
        otherTicks[scope].fetch_add(elapsed, std::memory_order_relaxed);
        otherCalls[scope].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ticks[scope] += elapsed;
    ++calls[scope];
    if (outer) outerTicks += elapsed;
}
// One free-form line in SS2Hitch.log (for per-frame anomalies worth
// lining up against the stutter lines).
static void Note(const std::string& text)
{
    if (!Enabled()) return;
    static unsigned notes = 0;
    if (++notes > 3000) return;
    static const std::wstring path = SS2HookFilePath(L"SS2Hitch.log");
    SS2BackgroundFileWriter::Instance().Append(path, text + "\n");
}
struct Timer
{
    Scope scope; LONGLONG start;
    explicit Timer(Scope s) : scope(s), start(Begin()) {}
    ~Timer() { End(scope, start); }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;
};
static void EndFrame(uint64_t frame)
{
    if (!Enabled()) return;
    renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    StallSampler::frameStart.store(0, std::memory_order_release);
    static LONGLONG last = 0, frequency = 0;
    static double average = 0.0;
    static unsigned lines = 0;
    if (!frequency)
    {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        frequency = f.QuadPart ? f.QuadPart : 1;
    }
    const LONGLONG now = Now();
    const double ms = last ? double(now - last) * 1000.0 / double(frequency) : 0.0;
    last = now;
    LONGLONG bgTicks[ScopeCount]{};
    UINT bgCalls[ScopeCount]{};
    for (int i = 0; i < ScopeCount; ++i)
    {
        bgTicks[i] = otherTicks[i].exchange(0, std::memory_order_relaxed);
        bgCalls[i] = otherCalls[i].exchange(0, std::memory_order_relaxed);
    }
    const bool hitch = average > 0.0 && frame > 300 &&
        ms > average * 2.2 && ms > average + 12.0;
    if (hitch && lines < 4000)
    {
        ++lines;
        std::string text;
        char part[160];
        if (lines == 1)
            text += "# Present = the previous frame's Present (driver"
                " and GPU wait). Passes from ActorCapture on run inside"
                " the calls before them. Elsewhere = the game's own CPU"
                " work outside every hooked call. bg = other threads.\n"
                "# Samples line: where the render thread was found during"
                " the stutter, sampled about once a millisecond. At = the"
                " function it was in; GameCode = the nearest game code"
                " (module+offset); Modules = DLLs on the stack.\n";
        // The frame that just ended (frame numbers in the hook log and
        // SS2GpuProfile.log count the same way).
        std::snprintf(part, sizeof(part), "Frame=%llu Ms=%.1f AverageMs=%.1f",
            static_cast<unsigned long long>(frame ? frame - 1 : 0), ms, average);
        text += part;
        const double toMs = 1000.0 / double(frequency);
        for (int i = 0; i < ScopeCount; ++i)
        {
            if (!calls[i] && !bgCalls[i]) continue;
            std::snprintf(part, sizeof(part), " %s=%.2f/%u", kNames[i],
                double(ticks[i]) * toMs, calls[i]);
            text += part;
            if (bgCalls[i])
            {
                std::snprintf(part, sizeof(part), "(bg %.2f/%u)",
                    double(bgTicks[i]) * toMs, bgCalls[i]);
                text += part;
            }
        }
        const double accounted = double(outerTicks) * toMs;
        std::snprintf(part, sizeof(part), " InHook=%.1f Elsewhere=%.1f\n", accounted,
            ms > accounted ? ms - accounted : 0.0);
        text += part;
        const std::string where = StallSampler::Summary();
        if (!where.empty()) text += where + "\n";
        static const std::wstring path = SS2HookFilePath(L"SS2Hitch.log");
        SS2BackgroundFileWriter::Instance().Append(path, text);
    }
    // Hitches do not drag the baseline up.
    if (ms > 0.0 && !hitch)
        average = average > 0.0 ? average * 0.95 + ms * 0.05 : ms;
    for (int i = 0; i < ScopeCount; ++i)
    { ticks[i] = 0; calls[i] = 0; }
    outerTicks = 0;
    StallSampler::BeginFrame(average, frequency);
}
} // namespace HitchProbe


// GPU time per stage ([Logging] GpuProfile=1): timestamps are written into
// the GPU's command stream at the start of each stage of the frame (the
// game's world, the hook's passes, upscaling, the game's post and HUD).
// Each stage's time is the gap to the next mark. Results are read back a
// few frames later without waiting, averaged over 300 frames, and written
// to SS2GpuProfile.log beside the ini.
namespace GpuProfiler
{
static constexpr UINT kSlots = 5, kMarks = 48;
struct Slot
{
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* stamps[kMarks]{};
    const char* labels[kMarks]{};
    LONGLONG cpu[kMarks]{}; // When each mark was issued on the CPU.
    uint64_t frame = 0;
    UINT count = 0;
    bool open = false, pending = false;
};
static Slot slots[kSlots];
static UINT current = 0;
static ID3D11DeviceContext* context = nullptr;
static ID3D11Device* device = nullptr;
static bool failed = false;
struct Total { const char* label; double ms; };
static Total totals[kMarks];
static UINT totalCount = 0, framesSummed = 0;
static double frameMs = 0.0;
static bool Enabled()
{
    static const bool enabled = GetPrivateProfileIntW(L"Logging",
        L"GpuProfile", 0, HookIniPath().c_str()) != 0;
    return enabled;
}
static void Write(const std::string& text)
{
    static const std::wstring path = SS2HookFilePath(L"SS2GpuProfile.log");
    SS2BackgroundFileWriter::Instance().Append(path, text + "\n");
}
static bool Ready(ID3D11DeviceContext* ctx)
{
    if (failed || !Enabled() || !ctx) return false;
    if (!device)
    {
        ctx->GetDevice(&device);
        if (!device) { failed = true; return false; }
        context = ctx;
        context->AddRef();
        D3D11_QUERY_DESC dq{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        D3D11_QUERY_DESC tq{ D3D11_QUERY_TIMESTAMP, 0 };
        for (auto& slot : slots)
        {
            if (FAILED(device->CreateQuery(&dq, &slot.disjoint))) { failed = true; return false; }
            for (auto*& q : slot.stamps)
                if (FAILED(device->CreateQuery(&tq, &q))) { failed = true; return false; }
        }
        Write("# GPU milliseconds per stage, averaged; each stage runs until the next one starts.");
        Write("# SPIKE lines: Stage=GPU ms (cpu = CPU ms between the same marks). A stage"
            " whose GPU time matches its CPU time was waiting for the CPU to send work"
            " (the game or the hook busy, or Present waiting); a stage with far more"
            " GPU than CPU time was slow on the GPU. Frame= matches SS2Hitch.log.");
    }
    return ctx == context;
}
// The start of a stage. Repeated labels in one frame add up.
static void Mark(ID3D11DeviceContext* ctx, const char* label)
{
    if (!Ready(ctx)) return;
    Slot& slot = slots[current];
    if (!slot.open || slot.count >= kMarks) return;
    slot.labels[slot.count] = label;
    slot.cpu[slot.count] = HitchProbe::Now();
    context->End(slot.stamps[slot.count++]);
}
static void Collect()
{
    for (UINT n = 1; n <= kSlots; ++n)
    {
        Slot& slot = slots[(current + n) % kSlots];
        if (!slot.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        if (context->GetData(slot.disjoint, &dj, sizeof(dj),
                D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        UINT64 stamp[kMarks]{};
        bool ok = !dj.Disjoint && dj.Frequency;
        for (UINT i = 0; ok && i < slot.count; ++i)
            ok = context->GetData(slot.stamps[i], &stamp[i], sizeof(UINT64),
                D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!ok && dj.Disjoint) slot.pending = false;
        if (!ok) continue;
        slot.pending = false;
        if (slot.count < 2) continue;
        const double toMs = 1000.0 / static_cast<double>(dj.Frequency);
        // A frame far slower than usual on the GPU gets its own line, so
        // stutters can be traced to the stage that caused them.
        {
            static double average = 0.0;
            static unsigned spikes = 0, seen = 0;
            const double total = static_cast<double>(stamp[slot.count - 1] - stamp[0]) * toMs;
            const bool spike = seen > 120 && average > 0.0 &&
                total > average * 1.8 && total > average + 4.0;
            if (spike && spikes < 2000)
            {
                ++spikes;
                std::ostringstream line;
                line.setf(std::ios::fixed);
                line.precision(2);
                static double cpuToMs = 0.0;
                if (cpuToMs == 0.0)
                {
                    LARGE_INTEGER f{};
                    QueryPerformanceFrequency(&f);
                    cpuToMs = 1000.0 / double(f.QuadPart ? f.QuadPart : 1);
                }
                line << "SPIKE Frame=" << slot.frame << " FrameGPU=" << total
                     << " FrameCPU=" << double(slot.cpu[slot.count - 1] - slot.cpu[0]) * cpuToMs
                     << " AverageGPU=" << average;
                for (UINT i = 0; i + 1 < slot.count; ++i)
                {
                    const double ms = static_cast<double>(stamp[i + 1] - stamp[i]) * toMs;
                    const double cpuMs = double(slot.cpu[i + 1] - slot.cpu[i]) * cpuToMs;
                    if (ms >= 0.25 || cpuMs >= 2.0)
                        line << " " << slot.labels[i] << "=" << ms << "(cpu " << cpuMs << ")";
                }
                Write(line.str());
            }
            ++seen;
            if (!spike) average = average > 0.0 ? average * 0.95 + total * 0.05 : total;
        }
        // The last mark is the end of the frame.
        for (UINT i = 0; i + 1 < slot.count; ++i)
        {
            const double ms = static_cast<double>(stamp[i + 1] - stamp[i]) * toMs;
            UINT t = 0;
            while (t < totalCount && std::strcmp(totals[t].label, slot.labels[i]) != 0) ++t;
            if (t == totalCount && totalCount < kMarks) totals[totalCount++] = { slot.labels[i], 0.0 };
            if (t < totalCount) totals[t].ms += ms;
        }
        frameMs += static_cast<double>(stamp[slot.count - 1] - stamp[0]) * toMs;
        if (++framesSummed >= 300)
        {
            std::ostringstream line;
            line.setf(std::ios::fixed);
            line.precision(2);
            line << "Frames=" << framesSummed << " FrameGPU=" << frameMs / framesSummed;
            for (UINT t = 0; t < totalCount; ++t)
                line << " " << totals[t].label << "=" << totals[t].ms / framesSummed;
            Write(line.str());
            totalCount = 0;
            framesSummed = 0;
            frameMs = 0.0;
        }
    }
}
// At Present: close this frame and open the next.
static void FrameBoundary(uint64_t frame)
{
    if (!context || failed) return;
    Slot& slot = slots[current];
    if (slot.open)
    {
        if (slot.count < kMarks)
        {
            slot.labels[slot.count] = "End";
            slot.cpu[slot.count] = HitchProbe::Now();
            context->End(slot.stamps[slot.count++]);
        }
        context->End(slot.disjoint);
        slot.open = false;
        slot.pending = true;
    }
    Collect();
    current = (current + 1) % kSlots;
    Slot& next = slots[current];
    if (next.pending) return; // Still in flight: skip measuring this frame.
    next.count = 0;
    next.open = true;
    next.frame = frame;
    context->Begin(next.disjoint);
    next.labels[next.count] = "World";
    next.cpu[next.count] = HitchProbe::Now();
    context->End(next.stamps[next.count++]);
}
static void Reset()
{
    for (auto& slot : slots)
    {
        if (slot.disjoint) { slot.disjoint->Release(); slot.disjoint = nullptr; }
        for (auto*& q : slot.stamps)
            if (q) { q->Release(); q = nullptr; }
        slot.count = 0;
        slot.open = false;
        slot.pending = false;
    }
    if (context) { context->Release(); context = nullptr; }
    if (device) { device->Release(); device = nullptr; }
    current = 0;
    totalCount = 0;
    framesSummed = 0;
    frameMs = 0.0;
    failed = false;
}
} // namespace GpuProfiler
static bool HitchLogEnabled() { return HitchProbe::Enabled(); }
// Hitch timing for the Present and device hooks in other files.
long long ContextHookHitchBegin() { return HitchProbe::Begin(); }
void ContextHookHitchEnd(int scope, long long start)
{
    if (scope == ContextHookHitchPresent)
        HitchProbe::End(HitchProbe::PresentCall, start);
    else if (scope == ContextHookHitchCreateShader)
        HitchProbe::End(HitchProbe::CreateShader, start);
    else if (scope == ContextHookHitchCreateTexture)
        HitchProbe::End(HitchProbe::CreateTexture, start);
    else if (scope == ContextHookHitchPresentWork)
        HitchProbe::End(HitchProbe::PresentHook, start);
    else if (scope == ContextHookHitchCreateOther)
        HitchProbe::End(HitchProbe::CreateOther, start);
}

void ContextHookSetFrame(uint64_t frame)
{
    HitchProbe::EndFrame(frame);
    GpuProfiler::FrameBoundary(frame);
    g_frame.store(frame, std::memory_order_relaxed);
}
