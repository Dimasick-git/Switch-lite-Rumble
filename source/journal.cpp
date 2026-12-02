#include "journal.hpp"
#include <atomic>
#include <cstdarg>
#include <cstring>

namespace ams::ryzrumble {
namespace {
constexpr const char* FlagPath = "sdmc:/config/ryazhahand/log.flag";
constexpr const char* LogDirectory = "sdmc:/config/ryz-lite-rumble";
constexpr const char* LogPath = "sdmc:/config/ryz-lite-rumble/runtime.log";
constexpr s64 MaxLogSize = 256 * 1024;
constexpr size_t QueueSize = 16 * 1024;

std::atomic<int> flag_state{-1};
constinit os::SdkMutex queue_mutex, file_mutex;
char queue[QueueSize];
size_t queued = 0;
u32 dropped = 0;
char pending[QueueSize];

u64 Now() { return armTicksToNs(armGetSystemTick()) / 1'000'000ULL; }
}

bool LogEnabled() {
    const int known = flag_state.load(std::memory_order_acquire);
    if (known >= 0) return known == 1;
    // GetEntryType asks the file system about the path (fsFsGetEntryType) and
    // never opens the file: an open file could not be rewritten or deleted.
    fs::DirectoryEntryType type{};
    const Result rc = fs::GetEntryType(std::addressof(type), FlagPath);
    if (R_SUCCEEDED(rc)) {
        const bool on = type == fs::DirectoryEntryType_File;
        flag_state.store(on ? 1 : 0, std::memory_order_release);
        return on;
    }
    if (fs::ResultPathNotFound::Includes(rc)) {
        flag_state.store(0, std::memory_order_release);
        return false;
    }
    // The card is not ready: no answer is kept, the next line asks again.
    return false;
}

void Logf(const char* format, ...) {
    if (!LogEnabled()) return;
    char line[400];
    const int prefix = util::SNPrintf(line, sizeof(line), "%llu ", static_cast<unsigned long long>(Now()));
    std::va_list args;
    va_start(args, format);
    const int body = util::VSNPrintf(line + prefix, sizeof(line) - prefix, format, args);
    va_end(args);
    size_t length = std::min<size_t>(static_cast<size_t>(prefix) + std::max(body, 0), sizeof(line) - 2);
    line[length++] = '\n';
    std::scoped_lock lk(queue_mutex);
    if (queued + length > QueueSize) { ++dropped; return; }
    std::memcpy(queue + queued, line, length);
    queued += length;
}

void Log(const char* message, u32 result) {
    Logf("%s: %08X", message, result);
}

void FlushLog() {
    if (!LogEnabled()) return;
    std::scoped_lock file_lock(file_mutex);
    size_t size = 0;
    u32 lost = 0;
    {
        std::scoped_lock lk(queue_mutex);
        size = queued; lost = dropped;
        std::memcpy(pending, queue, queued);
        queued = 0; dropped = 0;
    }
    if (!size && !lost) return;
    static bool directory_ready = false;
    if (!directory_ready) {
        AMS_UNUSED(fs::CreateDirectory("sdmc:/config"));
        AMS_UNUSED(fs::CreateDirectory(LogDirectory));
        directory_ready = true;
    }
    AMS_UNUSED(fs::CreateFile(LogPath, 0));
    fs::FileHandle file;
    if (R_FAILED(fs::OpenFile(std::addressof(file), LogPath, fs::OpenMode_Write | fs::OpenMode_AllowAppend))) return;
    ON_SCOPE_EXIT { fs::CloseFile(file); };
    s64 offset = 0;
    if (R_FAILED(fs::GetFileSize(std::addressof(offset), file))) return;
    if (offset > MaxLogSize && R_SUCCEEDED(fs::SetFileSize(file, 0))) offset = 0;
    if (lost) {
        char note[80];
        const int length = util::SNPrintf(note, sizeof(note), "%llu journal: %u lines dropped\n",
            static_cast<unsigned long long>(Now()), lost);
        if (R_SUCCEEDED(fs::WriteFile(file, offset, note, length, fs::WriteOption::None))) offset += length;
    }
    if (size) AMS_UNUSED(fs::WriteFile(file, offset, pending, size, fs::WriteOption::None));
    AMS_UNUSED(fs::FlushFile(file));
}
}
