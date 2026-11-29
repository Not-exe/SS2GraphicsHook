#pragma once

#include <Windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// Set in DllMain(DLL_PROCESS_DETACH) when the process is terminating
// (reserved != nullptr) so static COM-owning destructors skip D3D11/DXGI
// Release() calls after graphics drivers may already be tearing down.
inline std::atomic<bool>& SS2ProcessTerminatingFlag()
{
    static std::atomic<bool> terminating{ false };
    return terminating;
}
inline bool SS2IsProcessTerminating()
{
    return SS2ProcessTerminatingFlag().load(std::memory_order_acquire);
}

// The log switch is read on the first log call in each translation unit.
// Restart the game after changing it. Default off if the INI is absent.
inline bool SS2HookLoggingEnabled()
{
    static const bool enabled = []() -> bool
    {
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&SS2HookLoggingEnabled),
                &self) || !self)
            return false;
        wchar_t modulePath[MAX_PATH]{};
        if (!GetModuleFileNameW(self, modulePath, MAX_PATH)) return false;
        std::wstring ini = modulePath;
        const size_t slash = ini.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return false;
        ini.resize(slash + 1);
        ini += L"SS2DLSS.ini";
        return GetPrivateProfileIntW(L"Logging", L"SS2GraphicsHook", 0,
            ini.c_str()) != 0;
    }();
    return enabled;
}

// Appends text to log files on a background thread, so a log write never
// holds up the game: opening, writing and closing a file can take tens of
// milliseconds while antivirus scans it (seen as 60-150 ms stutters in
// SS2Hitch.log while the logs themselves were being written). Files stay
// open; what is queued is written about ten times a second. Whatever is
// still queued is written when the game exits; after a crash the last
// fraction of a second can be missing.
class SS2BackgroundFileWriter
{
public:
    static SS2BackgroundFileWriter& Instance()
    {
        static SS2BackgroundFileWriter writer;
        return writer;
    }
    void Append(const std::wstring& path, const std::string& text)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& item : pending_)
            if (item.first == path) { item.second += text; return; }
        pending_.emplace_back(path, text);
        if (!started_)
        {
            started_ = true;
            HANDLE thread = CreateThread(nullptr, 64 * 1024, &Main, this, 0, nullptr);
            if (thread) CloseHandle(thread);
            else threadFailed_ = true;
        }
        if (threadFailed_) WriteLocked(); // No thread: write here instead.
    }
    void Flush()
    {
        Batch batch;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            batch.swap(pending_);
        }
        Write(batch);
    }
    ~SS2BackgroundFileWriter()
    {
        // At exit the writer thread is already gone; if it held the lock
        // when it was stopped, skip rather than wait forever.
        if (!mutex_.try_lock()) return;
        WriteLocked();
        mutex_.unlock();
        for (auto& file : files_)
            if (file.second != INVALID_HANDLE_VALUE) CloseHandle(file.second);
    }

private:
    using Batch = std::vector<std::pair<std::wstring, std::string>>;
    static DWORD WINAPI Main(void* self)
    {
        auto* writer = static_cast<SS2BackgroundFileWriter*>(self);
        for (;;)
        {
            Sleep(100);
            Batch batch;
            {
                std::lock_guard<std::mutex> lock(writer->mutex_);
                batch.swap(writer->pending_);
            }
            writer->Write(batch);
        }
    }
    void WriteLocked()
    {
        Batch batch;
        batch.swap(pending_);
        Write(batch);
    }
    // Only the writer thread (or, without one, the caller under the lock)
    // gets here, so files_ needs no lock of its own.
    void Write(const Batch& batch)
    {
        if (batch.empty()) return;
        std::lock_guard<std::mutex> writeLock(writeMutex_);
        for (const auto& item : batch)
        {
            if (item.second.empty()) continue;
            HANDLE file = INVALID_HANDLE_VALUE;
            bool found = false;
            for (auto& open : files_)
                if (open.first == item.first) { file = open.second; found = true; break; }
            if (!found)
            {
                file = CreateFileW(item.first.c_str(), FILE_APPEND_DATA,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                files_.emplace_back(item.first, file);
            }
            if (file == INVALID_HANDLE_VALUE) continue;
            DWORD written = 0;
            WriteFile(file, item.second.data(), static_cast<DWORD>(item.second.size()),
                &written, nullptr);
        }
    }

    std::mutex mutex_;
    std::mutex writeMutex_;
    Batch pending_;
    std::vector<std::pair<std::wstring, HANDLE>> files_;
    bool started_ = false, threadFailed_ = false;
};

// A file beside this DLL (and SS2DLSS.ini).
inline std::wstring SS2HookFilePath(const wchar_t* name)
{
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH]{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&SS2HookLoggingEnabled), &self) ||
        !GetModuleFileNameW(self, path, MAX_PATH))
        return name;
    std::wstring file = path;
    const size_t slash = file.find_last_of(L"\\/");
    file.resize(slash == std::wstring::npos ? 0 : slash + 1);
    return file + name;
}

inline void SS2HookLogFlush()
{
    if (!SS2HookLoggingEnabled()) return;
    SS2BackgroundFileWriter::Instance().Flush();
}

// Appends one line to SS2GraphicsHook.log when [Logging] SS2GraphicsHook=1.
inline void SS2HookLog(const std::string& line)
{
    if (!SS2HookLoggingEnabled()) return;
    static const std::wstring path = SS2HookFilePath(L"SS2GraphicsHook.log");
    SS2BackgroundFileWriter::Instance().Append(path, line + "\r\n");
    if (IsDebuggerPresent())
        OutputDebugStringA(("[SS2GraphicsHook] " + line + "\n").c_str());
}
