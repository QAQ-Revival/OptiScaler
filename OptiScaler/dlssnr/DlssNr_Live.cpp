#include "pch.h"

#include "DlssNr_Live.h"
#include "DlssNrFeature_Dx12.h"
#include "DlssNrFeature_Vk.h"

#include <Config.h>

#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

namespace
{
using Values = std::map<std::string, float>;

struct Status
{
    bool enabled = false;
    bool running = false;
    int cost = 0; // Hundredths of a millisecond, so equal readings compare equal.
    std::string reason;

    bool operator==(const Status&) const = default;
};

std::mutex guard;
std::optional<Values> pending;
std::atomic<bool> hasPending { false };
Status current;

// Only complete files count: the writer replaces the file whole, and `end` is its last line. Shared for deletion
// too, or a replacement that arrives during the read would fail.
std::optional<Values> Read(const std::filesystem::path& file)
{
    const auto handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (handle == INVALID_HANDLE_VALUE)
        return std::nullopt;

    char bytes[4096];
    DWORD count = 0;
    const bool ok = ReadFile(handle, bytes, sizeof(bytes), &count, nullptr) != 0;
    CloseHandle(handle);

    if (!ok)
        return std::nullopt;

    std::istringstream in(std::string(bytes, count));
    Values values;

    for (std::string line; std::getline(in, line);)
    {
        const auto at = line.find('=');

        if (at == std::string::npos)
            continue;

        char* end = nullptr;
        const auto text = line.substr(at + 1);
        const float value = std::strtof(text.c_str(), &end);

        if (end != text.c_str() && std::isfinite(value))
            values[line.substr(0, at)] = value;
    }

    if (!values.contains("end"))
        return std::nullopt;

    return values;
}

void Write(const std::filesystem::path& file, const Status& status)
{
    auto temporary = file;
    temporary += L".new";

    std::string reason;
    for (const char c : status.reason)
    {
        if (c >= ' ' && c != '"' && c != '\\')
            reason += c;
    }

    {
        std::ofstream out(temporary, std::ios::trunc);
        out << "{\"pid\":" << GetCurrentProcessId() << ",\"enabled\":" << (status.enabled ? "true" : "false")
            << ",\"running\":" << (status.running ? "true" : "false") << ",\"cost\":" << status.cost / 100.0
            << ",\"reason\":\"" << reason << "\"}\n";
    }

    MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void Work(std::filesystem::path file)
{
    const auto report = file.parent_path() / L"dlss5-status.json";
    FILETIME seen {};
    std::optional<Status> written;
    ULONGLONG writtenAt = 0;

    for (;; Sleep(100))
    {
        WIN32_FILE_ATTRIBUTE_DATA data {};

        if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data) &&
            CompareFileTime(&data.ftLastWriteTime, &seen) != 0)
        {
            // Left unseen when it could not be read, so the next round tries again.
            if (auto values = Read(file))
            {
                seen = data.ftLastWriteTime;
                std::lock_guard lock(guard);
                pending = std::move(values);
                hasPending = true;
            }
        }

        Status status;
        {
            std::lock_guard lock(guard);
            status = current;
        }

        // A change is told at once, a new cost once a second. The file's age tells QAQR whether the game still runs.
        const auto now = GetTickCount64();
        const bool changed = !written || written->enabled != status.enabled || written->running != status.running ||
                             written->reason != status.reason;

        if (changed || now - writtenAt >= 1000)
        {
            Write(report, status);
            written = status;
            writtenAt = now;
        }
    }
}

void Apply(const Values& values, std::optional<float>& revision, int& key, int& modifiers)
{
    auto& cfg = *Config::Instance();

    // An unchanged value is left alone: some of them make the model rebuild.
    const auto set = [&](const char* name, auto& option)
    {
        const auto found = values.find(name);

        if (found == values.end())
            return;

        using T = std::remove_cvref_t<decltype(option.value_or_default())>;
        const T value = static_cast<T>(found->second);

        if (option.value_or_default() != value)
            option = value;
    };

    set("TransferStrength", cfg.DlssNrTransferStrength);
    set("ColourStrength", cfg.DlssNrColourStrength);
    set("WorkingScale", cfg.DlssNrWorkingScale);
    set("Preset", cfg.DlssNrPreset);
    set("Style", cfg.DlssNrStyle);
    set("Intensity", cfg.DlssNrIntensity);
    set("LocalStructure", cfg.DlssNrLocalStructure);
    set("LocalTone", cfg.DlssNrLocalTone);
    set("SkinStructure", cfg.DlssNrSkinStructure);
    set("AutoMask", cfg.DlssNrAutoMask);
    set("MaxRatio", cfg.DlssNrMaxRatio);
    set("WhitePointTrim", cfg.DlssNrWhitePointTrim);

    const auto number = [&](const char* name, float fallback)
    {
        const auto found = values.find(name);
        return found == values.end() ? fallback : found->second;
    };

    key = static_cast<int>(number("key", 0));
    modifiers = static_cast<int>(number("modifiers", 0));

    const float next = number("revision", 0);

    if (revision != next)
    {
        revision = next;
        set("enabled", cfg.DlssNrEnabled);
    }
}

bool Pressed(int key, int modifiers)
{
    if (key <= 0 || key > 0xFE)
        return false;

    // Read even while another window is in front, so a press there is not kept for later.
    const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
    static bool held = false;
    const bool fresh = down && !held;
    held = down;

    if (!fresh)
        return false;

    const auto on = [](int which) { return (GetAsyncKeyState(which) & 0x8000) != 0; };
    const int pressed = (on(VK_CONTROL) ? 1 : 0) | (on(VK_MENU) ? 2 : 0) | (on(VK_SHIFT) ? 4 : 0);

    if (pressed != modifiers)
        return false;

    DWORD owner = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &owner);
    return owner == GetCurrentProcessId();
}
} // namespace

namespace DlssNr::Live
{
void Tick(bool vulkan)
{
    auto& cfg = *Config::Instance();

    if (!cfg.DlssNrLiveFile.has_value())
        return;

    // The render thread owns these.
    static std::optional<float> revision;
    static int key = 0, modifiers = 0;
    static ULONGLONG sampled = 0;

    static const bool started = [&]
    {
        std::thread(Work, std::filesystem::path(cfg.DlssNrLiveFile.value())).detach();
        return true;
    }();
    (void) started;

    if (hasPending.exchange(false))
    {
        std::optional<Values> values;
        {
            std::lock_guard lock(guard);
            values = std::exchange(pending, std::nullopt);
        }

        if (values)
            Apply(*values, revision, key, modifiers);
    }

    bool enabled = cfg.DlssNrEnabled.value_or_default();

    if (Pressed(key, modifiers))
    {
        enabled = !enabled;
        cfg.DlssNrEnabled = enabled;
        LOG_INFO("DLSS-NR switched {} by its key", enabled ? "on" : "off");
        sampled = 0;
    }

    const auto now = GetTickCount64();

    if (now - sampled < 200)
        return;

    sampled = now;

    Status status;
    status.enabled = enabled;
    status.running = enabled && (vulkan ? IsRunningVk() : IsRunning());

    if (const auto cost = vulkan ? LastGpuTimeVk() : LastGpuTime(); cost && status.running)
        status.cost = static_cast<int>(std::lround(*cost * 100.0));

    if (const char* reason = vulkan ? FailureReasonVk() : FailureReason(); reason != nullptr && enabled)
        status.reason = reason;

    std::lock_guard lock(guard);
    current = std::move(status);
}
} // namespace DlssNr::Live
