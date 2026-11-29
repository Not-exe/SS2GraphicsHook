// ContextHook/StallSampler.inl
// Finds where the game's render thread spends a stutter frame when the time
// is outside every hooked call ("Elsewhere" in SS2Hitch.log), which the hook
// cannot otherwise see. Runs only with [Logging] HitchLog=1.
//
// Once a frame has run well past the usual frame time, a sampling thread
// pauses the render thread about once a millisecond, notes where it is and
// copies the top of its stack, and lets it go again (tens of microseconds).
// When the frame is written to SS2Hitch.log as a stutter, a second line
// lists the functions it was found in most often (system DLLs by their
// exported name, the game by module+offset) and the game's code that led
// there. Nothing is sampled during normal frames.
//
// Off in normal builds: pausing another thread and reading its registers
// (SuspendThread / GetThreadContext) is also what malware does to inject
// code, and antivirus heuristics flagged dxgi.dll as a trojan while it was
// compiled in. Build with SS2_STALL_SAMPLER=1 (Preprocessor Definitions)
// only to investigate a stutter; nothing of it is in the DLL otherwise.
//
// Part of ContextHook.cpp, which includes these files in order as one
// translation unit; not compiled on its own.

#ifndef SS2_STALL_SAMPLER
#define SS2_STALL_SAMPLER 0
#endif

#if SS2_STALL_SAMPLER
#include <psapi.h>

namespace StallSampler
{
static constexpr UINT kMaxSamples = 400;
static constexpr UINT kMaxReturns = 24;
static constexpr size_t kStackCopyBytes = 48u * 1024u;
struct Sample
{
    DWORD64 ip = 0;
    DWORD64 returns[kMaxReturns]{};
    UINT returnCount = 0;
};
static Sample samples[kMaxSamples];
static UINT sampleCount = 0;
static std::mutex sampleLock;
static std::atomic<LONGLONG> frameStart{ 0 };
static std::atomic<LONGLONG> startAfterTicks{ 0 };
static HANDLE target = nullptr;
static ULONG_PTR stackLow = 0, stackHigh = 0;
alignas(16) static unsigned char stackCopy[kStackCopyBytes];

// Code ranges of the loaded modules, for telling return addresses apart
// from other values on the stack. Rebuilt when a lookup misses.
struct CodeRange
{
    DWORD64 lo = 0, hi = 0, base = 0;
    std::string name;
    bool system = false;
};
static std::vector<CodeRange> ranges; // Sorted by lo.
static std::mutex rangeLock;

static void RebuildRanges()
{
    std::vector<CodeRange> fresh;
    HMODULE modules[1024]{};
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed))
        return;
    wchar_t windowsDir[MAX_PATH]{};
    const UINT windowsLength = GetWindowsDirectoryW(windowsDir, MAX_PATH);
    const UINT count = (std::min)(UINT(needed / sizeof(HMODULE)), 1024u);
    for (UINT m = 0; m < count; ++m)
    {
        const auto* base = reinterpret_cast<const unsigned char*>(modules[m]);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) continue;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) continue;
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(modules[m], path, MAX_PATH);
        const wchar_t* file = std::wcsrchr(path, L'\\');
        file = file ? file + 1 : path;
        std::string name;
        for (const wchar_t* c = file; *c; ++c)
            name += (*c >= 32 && *c < 127) ? char(*c) : '?';
        const bool system = windowsLength &&
            _wcsnicmp(path, windowsDir, windowsLength) == 0;
        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
        for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++section)
        {
            if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
            CodeRange r;
            r.base = reinterpret_cast<DWORD64>(base);
            r.lo = r.base + section->VirtualAddress;
            r.hi = r.lo + (std::max)(section->Misc.VirtualSize, section->SizeOfRawData);
            r.name = name;
            r.system = system;
            fresh.push_back(r);
        }
    }
    std::sort(fresh.begin(), fresh.end(),
        [](const CodeRange& a, const CodeRange& b) { return a.lo < b.lo; });
    std::lock_guard<std::mutex> lock(rangeLock);
    ranges.swap(fresh);
}

static const CodeRange* FindRange(DWORD64 address)
{
    // Caller holds rangeLock.
    auto it = std::upper_bound(ranges.begin(), ranges.end(), address,
        [](DWORD64 a, const CodeRange& r) { return a < r.lo; });
    if (it == ranges.begin()) return nullptr;
    --it;
    return address < it->hi ? &*it : nullptr;
}

// "module!Export+0x12" for an exported function of a system DLL, otherwise
// "module+0x1234" (the offset to look up in the game's executable).
static std::string Describe(DWORD64 address)
{
    std::lock_guard<std::mutex> lock(rangeLock);
    const CodeRange* r = FindRange(address);
    char text[160]{};
    if (!r)
    {
        std::snprintf(text, sizeof(text), "?%llx", static_cast<unsigned long long>(address));
        return text;
    }
    const DWORD rva = DWORD(address - r->base);
    const auto* base = reinterpret_cast<const unsigned char*>(r->base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const char* best = nullptr;
    DWORD bestRva = 0;
    if (r->system && dir.VirtualAddress && dir.Size)
    {
        const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(
            base + dir.VirtualAddress);
        const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
        const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
        const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
        for (DWORD i = 0; i < exports->NumberOfNames; ++i)
        {
            if (ordinals[i] >= exports->NumberOfFunctions) continue;
            const DWORD f = functions[ordinals[i]];
            if (f >= dir.VirtualAddress && f < dir.VirtualAddress + dir.Size) continue;
            if (f <= rva && f >= bestRva)
            {
                bestRva = f;
                best = reinterpret_cast<const char*>(base + names[i]);
            }
        }
    }
    if (best && rva - bestRva < 0x10000)
        std::snprintf(text, sizeof(text), "%s!%s+0x%x", r->name.c_str(), best, rva - bestRva);
    else
        std::snprintf(text, sizeof(text), "%s+0x%x", r->name.c_str(), rva);
    return text;
}

static LONGLONG Now()
{
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

static void TakeSample()
{
    std::lock_guard<std::mutex> lock(sampleLock);
    if (sampleCount >= kMaxSamples) return;
    // While the render thread is paused, nothing here may allocate or take
    // a lock it could be holding: only the context and a copy of its stack.
    alignas(16) CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (SuspendThread(target) == DWORD(-1)) return;
    const bool ok = GetThreadContext(target, &context) != 0;
    size_t copied = 0;
    if (ok && context.Rsp >= stackLow && context.Rsp < stackHigh)
    {
        copied = (std::min)(kStackCopyBytes, size_t(stackHigh - context.Rsp));
        std::memcpy(stackCopy, reinterpret_cast<const void*>(context.Rsp), copied);
    }
    ResumeThread(target);
    if (!ok) return;
    Sample& s = samples[sampleCount++];
    s.ip = context.Rip;
    s.returnCount = 0;
    std::lock_guard<std::mutex> rangeGuard(rangeLock);
    for (size_t at = 0; at + 8 <= copied && s.returnCount < kMaxReturns; at += 8)
    {
        DWORD64 value = 0;
        std::memcpy(&value, stackCopy + at, 8);
        if (value > 0x10000 && FindRange(value)) s.returns[s.returnCount++] = value;
    }
}

static DWORD WINAPI SamplerMain(void*)
{
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;)
    {
        if (timer)
        {
            LARGE_INTEGER due{};
            due.QuadPart = -10000; // 1 ms
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, INFINITE);
        }
        else
            Sleep(1);
        const LONGLONG start = frameStart.load(std::memory_order_acquire);
        const LONGLONG after = startAfterTicks.load(std::memory_order_relaxed);
        if (!start || !after || Now() - start < after) continue;
        TakeSample();
    }
}

// Render thread, from HitchProbe at each Present: starts the sampler on the
// first call and sets when sampling begins in the coming frame.
static void BeginFrame(double averageMs, LONGLONG frequency)
{
    static bool started = false, failed = false;
    if (!started && !failed)
    {
        started = true;
        target = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
            THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
        const NT_TIB* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
        stackLow = reinterpret_cast<ULONG_PTR>(tib->StackLimit);
        stackHigh = reinterpret_cast<ULONG_PTR>(tib->StackBase);
        RebuildRanges();
        HANDLE thread = target ? CreateThread(nullptr, 64 * 1024, SamplerMain,
            nullptr, 0, nullptr) : nullptr;
        if (thread)
        {
            SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
            CloseHandle(thread);
        }
        else failed = true;
    }
    if (failed) return;
    {
        std::lock_guard<std::mutex> lock(sampleLock);
        sampleCount = 0;
    }
    // Start sampling 8 ms past the usual frame time (and never before 16 ms),
    // so a stutter frame is covered from early on.
    const double ms = (std::max)(16.0, averageMs + 8.0);
    startAfterTicks.store(LONGLONG(ms * double(frequency) / 1000.0),
        std::memory_order_relaxed);
    // The stack can have moved (the game's thread is the same, but a fiber
    // or a grown stack would change it).
    const NT_TIB* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    stackLow = reinterpret_cast<ULONG_PTR>(tib->StackLimit);
    stackHigh = reinterpret_cast<ULONG_PTR>(tib->StackBase);
    frameStart.store(Now(), std::memory_order_release);
}

// One summary line for the frame that just ended, or empty without samples.
static std::string Summary()
{
    std::vector<Sample> taken;
    {
        std::lock_guard<std::mutex> lock(sampleLock);
        taken.assign(samples, samples + sampleCount);
    }
    if (taken.empty()) return {};
    // A module loaded since the last rebuild leaves addresses unresolved.
    {
        bool miss = false;
        {
            std::lock_guard<std::mutex> lock(rangeLock);
            for (const Sample& s : taken) if (!FindRange(s.ip)) { miss = true; break; }
        }
        if (miss) RebuildRanges();
    }
    std::unordered_map<std::string, UINT> leaf, game, modules;
    for (const Sample& s : taken)
    {
        ++leaf[Describe(s.ip)];
        // The first place in the game's own code (not a Windows DLL) on the
        // way down from the leaf: what the game was doing.
        std::string gameFrame;
        std::unordered_set<std::string> seen;
        auto visit = [&](DWORD64 address) {
            std::lock_guard<std::mutex> lock(rangeLock);
            const CodeRange* r = FindRange(address);
            if (!r) return;
            seen.insert(r->name);
            if (gameFrame.empty() && !r->system)
            {
                char text[160]{};
                std::snprintf(text, sizeof(text), "%s+0x%llx", r->name.c_str(),
                    static_cast<unsigned long long>(address - r->base));
                gameFrame = text;
            }
        };
        visit(s.ip);
        for (UINT i = 0; i < s.returnCount; ++i) visit(s.returns[i]);
        if (!gameFrame.empty()) ++game[gameFrame];
        for (const std::string& m : seen) ++modules[m];
    }
    auto top = [](const std::unordered_map<std::string, UINT>& counts, size_t n) {
        std::vector<std::pair<std::string, UINT>> sorted(counts.begin(), counts.end());
        std::sort(sorted.begin(), sorted.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string text;
        for (size_t i = 0; i < sorted.size() && i < n; ++i)
            text += " " + sorted[i].first + "=" + std::to_string(sorted[i].second);
        return text;
    };
    return "  Samples=" + std::to_string(taken.size()) +
        " | At:" + top(leaf, 6) + " | GameCode:" + top(game, 6) +
        " | Modules:" + top(modules, 8);
}
} // namespace StallSampler
#else
namespace StallSampler
{
static std::atomic<LONGLONG> frameStart{ 0 };
static void BeginFrame(double, LONGLONG) {}
static std::string Summary() { return {}; }
} // namespace StallSampler
#endif
