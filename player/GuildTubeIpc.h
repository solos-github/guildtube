#pragma once

#include <Windows.h>
#include <cstddef>
#include <cstdint>
#include <string>

namespace GuildTubeIpc {
    static_assert(sizeof(LONG) == 4, "GuildTube IPC requires 32-bit LONG");
    static_assert(sizeof(wchar_t) == 2, "GuildTube IPC requires Windows UTF-16 wchar_t");
    constexpr uint32_t kMagic = 0x47545542; // 'GTUB'
    constexpr uint32_t kVersion = 2;
    constexpr int kWidth = 896;
    constexpr int kHeight = 504;
    constexpr int kBytesPerPixel = 4;
    constexpr size_t kFrameBytes = static_cast<size_t>(kWidth) * kHeight * kBytesPerPixel;
    constexpr size_t kUrlChars = 2048;
    constexpr size_t kStatusChars = 512;

    enum class Command : LONG {
        None = 0,
        LoadUrl = 1,
        TogglePause = 2,
        Stop = 3,
        SetVolume = 4,
        Shutdown = 5,
        PlaylistNext = 6,
        PlaylistPrev = 7,
        SetFillCrop = 8,
    };

#pragma pack(push, 8)
    struct SharedState {
        uint32_t magic = kMagic;
        uint32_t version = kVersion;
        LONG player_ready = 0;
        LONG player_alive = 0;
        LONG frame_sequence = 0;
        LONG command_sequence = 0;
        LONG handled_command_sequence = 0;
        LONG command = static_cast<LONG>(Command::None);
        LONG volume = 45;
        LONG fill_crop = 1;
        wchar_t url[kUrlChars]{};
        wchar_t status[kStatusChars]{};
        uint8_t frame[kFrameBytes]{};
    };
#pragma pack(pop)

    inline std::wstring MappingName(const DWORD host_pid)
    {
        return L"Local\\GuildTube.Mapping." + std::to_wstring(host_pid);
    }

    inline std::wstring CommandEventName(const DWORD host_pid)
    {
        return L"Local\\GuildTube.Command." + std::to_wstring(host_pid);
    }
}
