#include "GuildTubeIpc.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

namespace BootstrapLog {
    static HANDLE file = INVALID_HANDLE_VALUE;

    static void Init()
    {
        wchar_t exe_path[32768]{};
        const DWORD n = GetModuleFileNameW(nullptr, exe_path, static_cast<DWORD>(std::size(exe_path)));
        std::wstring log_path;
        if (n && n < std::size(exe_path)) {
            log_path.assign(exe_path, n);
            const size_t slash = log_path.find_last_of(L"\\/");
            if (slash != std::wstring::npos) log_path.resize(slash + 1);
            log_path += L"guildtube-player-bootstrap.log";
        } else {
            log_path = L"guildtube-player-bootstrap.log";
        }
        file = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    static void Line(const wchar_t* text)
    {
        if (file == INVALID_HANDLE_VALUE) return;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t prefix[64]{};
        swprintf_s(prefix, L"[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        std::wstring line = prefix;
        line += text ? text : L"(null)";
        line += L"\r\n";
        const int bytes_needed = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (bytes_needed > 1) {
            // WideCharToMultiByte with cchWideChar=-1 includes the trailing NUL in bytes_needed.
            // Allocate that full size so the conversion cannot write past the std::string buffer.
            std::string utf8(static_cast<size_t>(bytes_needed), '\0');
            const int converted = WideCharToMultiByte(
                CP_UTF8, 0, line.c_str(), -1, utf8.data(), bytes_needed, nullptr, nullptr);
            if (converted > 1) {
                const DWORD payload_size = static_cast<DWORD>(converted - 1); // don't write trailing NUL to log
                DWORD written = 0;
                WriteFile(file, utf8.data(), payload_size, &written, nullptr);
                FlushFileBuffers(file);
            }
        }
    }

    static void Close()
    {
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
    }

    static LONG WINAPI UnhandledExceptionFilter(EXCEPTION_POINTERS* exception_info)
    {
        wchar_t buf[256]{};
        const DWORD code = exception_info && exception_info->ExceptionRecord
            ? exception_info->ExceptionRecord->ExceptionCode
            : 0;
        const void* address = exception_info && exception_info->ExceptionRecord
            ? exception_info->ExceptionRecord->ExceptionAddress
            : nullptr;
        swprintf_s(buf, L"UNHANDLED EXCEPTION: code=0x%08lX address=%p thread=%lu",
            code, address, GetCurrentThreadId());
        Line(buf);
        return EXCEPTION_EXECUTE_HANDLER;
    }
}

namespace {
    struct mpv_handle;
    struct mpv_render_context;

    enum mpv_render_param_type : int {
        MPV_RENDER_PARAM_INVALID = 0,
        MPV_RENDER_PARAM_API_TYPE = 1,
        MPV_RENDER_PARAM_SW_SIZE = 17,
        MPV_RENDER_PARAM_SW_FORMAT = 18,
        MPV_RENDER_PARAM_SW_STRIDE = 19,
        MPV_RENDER_PARAM_SW_POINTER = 20,
    };

    struct mpv_render_param {
        mpv_render_param_type type;
        void* data;
    };

    using mpv_create_fn = mpv_handle* (__cdecl*)();
    using mpv_initialize_fn = int (__cdecl*)(mpv_handle*);
    using mpv_terminate_destroy_fn = void (__cdecl*)(mpv_handle*);
    using mpv_set_option_string_fn = int (__cdecl*)(mpv_handle*, const char*, const char*);
    using mpv_command_fn = int (__cdecl*)(mpv_handle*, const char* const*);
    using mpv_error_string_fn = const char* (__cdecl*)(int);
    using mpv_render_context_create_fn = int (__cdecl*)(mpv_render_context**, mpv_handle*, mpv_render_param*);
    using mpv_render_context_update_fn = uint64_t (__cdecl*)(mpv_render_context*);
    using mpv_render_context_render_fn = int (__cdecl*)(mpv_render_context*, mpv_render_param*);
    using mpv_render_context_free_fn = void (__cdecl*)(mpv_render_context*);

    template <typename T>
    bool LoadProc(HMODULE module, const char* name, T& out)
    {
        const FARPROC proc = GetProcAddress(module, name);
        if (!proc) return false;
        static_assert(sizeof(proc) == sizeof(out));
        memcpy(&out, &proc, sizeof(out));
        return true;
    }

    std::string WideToUtf8(const std::wstring& value)
    {
        if (value.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, out.data(), n, nullptr, nullptr);
        out.resize(static_cast<size_t>(n - 1));
        return out;
    }

    std::string PathUtf8(const std::filesystem::path& p)
    {
        std::string s = WideToUtf8(p.wstring());
        std::replace(s.begin(), s.end(), '\\', '/');
        return s;
    }

    void SetStatus(GuildTubeIpc::SharedState* shared, const wchar_t* text)
    {
        if (!shared) return;
        wcsncpy_s(shared->status, text ? text : L"", _TRUNCATE);
    }

    void SetStatusUtf8(GuildTubeIpc::SharedState* shared, const std::string& text)
    {
        const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
        if (n <= 0) return;
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, w.data(), n);
        w.resize(static_cast<size_t>(n - 1));
        SetStatus(shared, w.c_str());
    }

    struct MpvApi {
        HMODULE module = nullptr;
        mpv_create_fn create = nullptr;
        mpv_initialize_fn initialize = nullptr;
        mpv_terminate_destroy_fn terminate_destroy = nullptr;
        mpv_set_option_string_fn set_option_string = nullptr;
        mpv_command_fn command = nullptr;
        mpv_error_string_fn error_string = nullptr;
        mpv_render_context_create_fn render_context_create = nullptr;
        mpv_render_context_update_fn render_context_update = nullptr;
        mpv_render_context_render_fn render_context_render = nullptr;
        mpv_render_context_free_fn render_context_free = nullptr;

        bool Load(const std::filesystem::path& path)
        {
            BootstrapLog::Line(L"LoadLibraryExW BEGIN");
            SetLastError(ERROR_SUCCESS);
            module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!module) {
                const DWORD err = GetLastError();
                wchar_t buf[256]{};
                swprintf_s(buf, L"LoadLibraryExW FAILED GetLastError=%lu (0x%08lX)", err, err);
                BootstrapLog::Line(buf);
                return false;
            }
            BootstrapLog::Line(L"LoadLibraryExW OK");

            auto load_one = [&](const char* name, auto& fn) -> bool {
                if (LoadProc(module, name, fn)) {
                    std::wstring msg = L"GetProcAddress OK: ";
                    msg.append(name, name + strlen(name));
                    BootstrapLog::Line(msg.c_str());
                    return true;
                }
                const DWORD err = GetLastError();
                wchar_t name_w[128]{};
                MultiByteToWideChar(CP_UTF8, 0, name, -1, name_w, static_cast<int>(std::size(name_w)));
                wchar_t buf[320]{};
                swprintf_s(buf, L"GetProcAddress FAILED: %s GetLastError=%lu (0x%08lX)", name_w, err, err);
                BootstrapLog::Line(buf);
                return false;
            };

            return load_one("mpv_create", create) &&
                   load_one("mpv_initialize", initialize) &&
                   load_one("mpv_terminate_destroy", terminate_destroy) &&
                   load_one("mpv_set_option_string", set_option_string) &&
                   load_one("mpv_command", command) &&
                   load_one("mpv_error_string", error_string) &&
                   load_one("mpv_render_context_create", render_context_create) &&
                   load_one("mpv_render_context_update", render_context_update) &&
                   load_one("mpv_render_context_render", render_context_render) &&
                   load_one("mpv_render_context_free", render_context_free);
        }

        void Unload()
        {
            if (module) FreeLibrary(module);
            *this = {};
        }
    };

    std::string ErrorText(const MpvApi& api, int code)
    {
        if (api.error_string) {
            if (const char* s = api.error_string(code)) return s;
        }
        return "mpv error " + std::to_string(code);
    }

    bool SetOption(MpvApi& api, mpv_handle* mpv, const char* key, const std::string& value, GuildTubeIpc::SharedState* shared)
    {
        const int r = api.set_option_string(mpv, key, value.c_str());
        if (r >= 0) return true;
        SetStatusUtf8(shared, std::string("mpv option failed: ") + key + ": " + ErrorText(api, r));
        return false;
    }
}

int wmain(int argc, wchar_t** argv)
{
    BootstrapLog::Init();
    SetUnhandledExceptionFilter(BootstrapLog::UnhandledExceptionFilter);
    BootstrapLog::Line(L"GuildTubePlayer v0.8.8 entered wmain");
    {
        wchar_t buf[128]{};
        swprintf_s(buf, L"argc=%d pid=%lu", argc, GetCurrentProcessId());
        BootstrapLog::Line(buf);
    }
    DWORD host_pid = 0;
    for (int i = 1; i + 1 < argc; ++i) {
        if (wcscmp(argv[i], L"--host-pid") == 0) {
            host_pid = wcstoul(argv[i + 1], nullptr, 10);
        }
    }
    if (!host_pid) { BootstrapLog::Line(L"FAIL: no --host-pid (return 22)"); BootstrapLog::Close(); return 22; }
    { wchar_t buf[128]{}; swprintf_s(buf, L"host_pid=%lu", host_pid); BootstrapLog::Line(buf); }

    // The host-process handle is only a convenience for detecting when Gw.exe exits.
    // Some Windows/Wine configurations deny OpenProcess(SYNCHRONIZE) even for a child
    // process. Do not make player startup depend on it. Normal shutdown is handled via IPC.
    HANDLE host_process = OpenProcess(SYNCHRONIZE, FALSE, host_pid);
    BootstrapLog::Line(host_process ? L"OpenProcess: OK" : L"OpenProcess: denied/unavailable; continuing");

    const std::wstring mapping_name = GuildTubeIpc::MappingName(host_pid);
    const std::wstring event_name = GuildTubeIpc::CommandEventName(host_pid);
    BootstrapLog::Line(L"Before OpenFileMappingW");
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mapping_name.c_str());
    BootstrapLog::Line(mapping ? L"OpenFileMappingW: OK" : L"OpenFileMappingW: FAILED");
    BootstrapLog::Line(L"Before OpenEventW");
    HANDLE command_event = OpenEventW(SYNCHRONIZE, FALSE, event_name.c_str());
    BootstrapLog::Line(command_event ? L"OpenEventW: OK" : L"OpenEventW: FAILED");
    if (!mapping || !command_event) {
        if (mapping) CloseHandle(mapping);
        if (command_event) CloseHandle(command_event);
        if (host_process) CloseHandle(host_process);
        BootstrapLog::Line(L"FAIL: mapping/event unavailable (return 24)");
        BootstrapLog::Close();
        return 24;
    }

    BootstrapLog::Line(L"Before MapViewOfFile");
    auto* shared = static_cast<GuildTubeIpc::SharedState*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GuildTubeIpc::SharedState)));
    if (!shared || shared->magic != GuildTubeIpc::kMagic || shared->version != GuildTubeIpc::kVersion) {
        if (shared) UnmapViewOfFile(shared);
        CloseHandle(mapping);
        CloseHandle(command_event);
        if (host_process) CloseHandle(host_process);
        BootstrapLog::Line(L"FAIL: MapViewOfFile/magic/version (return 25)");
        BootstrapLog::Close();
        return 25;
    }

    BootstrapLog::Line(L"IPC shared state validated");
    InterlockedExchange(&shared->player_alive, 1);
    SetStatus(shared, L"GuildTubePlayer gestartet; libmpv wird initialisiert...");

    wchar_t exe_buffer[32768]{};
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_buffer, static_cast<DWORD>(std::size(exe_buffer)));
    if (!exe_len || exe_len >= std::size(exe_buffer)) { BootstrapLog::Line(L"FAIL: GetModuleFileNameW (return 26)"); BootstrapLog::Close(); return 26; }
    BootstrapLog::Line(exe_buffer);
    const std::filesystem::path exe_path(exe_buffer);
    const auto runtime_dir = exe_path.parent_path();
    const auto mpv_path = runtime_dir / L"libmpv-2.dll";
    const auto ytdlp_path = runtime_dir / L"yt-dlp.exe";
    const auto deno_path = runtime_dir / L"deno.exe";
    const auto log_path = runtime_dir / L"guildtube-mpv.log";

    BootstrapLog::Line(L"Before libmpv LoadLibrary");
    MpvApi api;
    if (!api.Load(mpv_path)) {
        SetStatus(shared, L"libmpv-2.dll konnte im separaten Playerprozess nicht geladen werden.");
        InterlockedExchange(&shared->player_alive, 0);
        UnmapViewOfFile(shared);
        CloseHandle(mapping);
        CloseHandle(command_event);
        if (host_process) CloseHandle(host_process);
        BootstrapLog::Line(L"FAIL: libmpv LoadLibrary/GetProcAddress (return 30)");
        BootstrapLog::Close();
        return 30;
    }

    BootstrapLog::Line(L"libmpv loaded OK");
    BootstrapLog::Line(L"mpv_create BEGIN");
    mpv_handle* mpv = api.create();
    if (!mpv) {
        SetStatus(shared, L"mpv_create() fehlgeschlagen.");
        api.Unload();
        BootstrapLog::Line(L"mpv_create FAIL (return 31)");
        BootstrapLog::Close();
        return 31;
    }
    BootstrapLog::Line(L"mpv_create OK");

    BootstrapLog::Line(L"STAGE A BEGIN: idle after mpv_create (500 ms)");
    Sleep(500);
    BootstrapLog::Line(L"STAGE A survived");

    BootstrapLog::Line(L"STAGE B BEGIN: PathUtf8(yt-dlp)");
    const std::string ytdlp = PathUtf8(ytdlp_path);
    BootstrapLog::Line(L"STAGE B survived");

    BootstrapLog::Line(L"STAGE C BEGIN: PathUtf8(deno)");
    const std::string deno = PathUtf8(deno_path);
    BootstrapLog::Line(L"STAGE C survived");

    BootstrapLog::Line(L"STAGE D BEGIN: PathUtf8(log)");
    const std::string log = PathUtf8(log_path);
    BootstrapLog::Line(L"STAGE D survived");
    auto set_option_logged = [&](const char* key, const std::string& value) -> bool {
        std::wstring begin = L"SetOption BEGIN: ";
        begin.append(key, key + std::strlen(key));
        BootstrapLog::Line(begin.c_str());
        const bool ok = SetOption(api, mpv, key, value, shared);
        std::wstring done = ok ? L"SetOption OK: " : L"SetOption FAIL: ";
        done.append(key, key + std::strlen(key));
        BootstrapLog::Line(done.c_str());
        return ok;
    };

    if (!set_option_logged("config", "no") ||
        !set_option_logged("terminal", "no") ||
        !set_option_logged("vo", "libmpv") ||
        !set_option_logged("hwdec", "no") ||
        !set_option_logged("ytdl", "yes") ||
        !set_option_logged("ytdl-format", "bestvideo*[height<=720]+bestaudio/best[height<=720]") ||
        !set_option_logged("script-opts", "ytdl_hook-ytdl_path=" + ytdlp) ||
        !set_option_logged("ytdl-raw-options", "js-runtimes=deno:" + deno + ",yes-playlist=") ||
        !set_option_logged("log-file", log) ||
        !set_option_logged("msg-level", "all=v")) {
        BootstrapLog::Line(L"mpv options FAIL; before terminate_destroy (return 32)");
        api.terminate_destroy(mpv);
        api.Unload();
        BootstrapLog::Line(L"mpv options cleanup complete (return 32)");
        BootstrapLog::Close();
        return 32;
    }

    BootstrapLog::Line(L"mpv_initialize BEGIN");
    const int init = api.initialize(mpv);
    if (init < 0) {
        SetStatusUtf8(shared, "mpv_initialize failed: " + ErrorText(api, init));
        BootstrapLog::Line(L"mpv_initialize FAIL; before terminate_destroy (return 33)");
        api.terminate_destroy(mpv);
        api.Unload();
        BootstrapLog::Line(L"mpv_initialize cleanup complete (return 33)");
        BootstrapLog::Close();
        return 33;
    }
    BootstrapLog::Line(L"mpv_initialize OK");

    char api_type[] = "sw";
    mpv_render_param create_params[] = {
        {MPV_RENDER_PARAM_API_TYPE, api_type},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    mpv_render_context* render = nullptr;
    BootstrapLog::Line(L"render_context_create BEGIN (api=sw)");
    const int rr = api.render_context_create(&render, mpv, create_params);
    if (rr < 0 || !render) {
        SetStatusUtf8(shared, "render context failed: " + ErrorText(api, rr));
        BootstrapLog::Line(L"render_context_create FAIL; before terminate_destroy (return 34)");
        api.terminate_destroy(mpv);
        api.Unload();
        BootstrapLog::Line(L"render_context_create cleanup complete (return 34)");
        BootstrapLog::Close();
        return 34;
    }
    BootstrapLog::Line(L"render_context_create OK");

    BootstrapLog::Line(L"Player READY");
    InterlockedExchange(&shared->player_ready, 1);
    SetStatus(shared, L"Externer Player bereit.");

    LONG last_cmd = shared->handled_command_sequence;
    bool running = true;
    bool first_update_logged = false;
    bool first_render_attempt_logged = false;
    bool first_render_success_logged = false;
    BootstrapLog::Line(L"main loop ENTER");
    while (running) {
        if (host_process && WaitForSingleObject(host_process, 0) == WAIT_OBJECT_0) break;

        if (shared->command_sequence != last_cmd) {
            const LONG seq = shared->command_sequence;
            const auto command = static_cast<GuildTubeIpc::Command>(shared->command);
            switch (command) {
            case GuildTubeIpc::Command::LoadUrl: {
                // Reuse the same mpv instance, but reset the playback state as if a
                // fresh player had been started. This avoids stale playlist / pause
                // state from the previous YouTube item.
                std::wstring wurl(shared->url);
                const std::string url = WideToUtf8(wurl);
                BootstrapLog::Line(L"LoadUrl command received");
                BootstrapLog::Line((L"LoadUrl URL: " + wurl).c_str());

                const char* stop_args[] = {"stop", nullptr};
                const int stop_r = api.command(mpv, stop_args);
                BootstrapLog::Line(stop_r < 0 ? L"LoadUrl: stop FAILED" : L"LoadUrl: stop OK");

                const char* clear_args[] = {"playlist-clear", nullptr};
                const int clear_r = api.command(mpv, clear_args);
                BootstrapLog::Line(clear_r < 0 ? L"LoadUrl: playlist-clear FAILED" : L"LoadUrl: playlist-clear OK");

                const char* unpause_args[] = {"set", "pause", "no", nullptr};
                const int unpause_r = api.command(mpv, unpause_args);
                BootstrapLog::Line(unpause_r < 0 ? L"LoadUrl: pause=no FAILED" : L"LoadUrl: pause=no OK");
                if (unpause_r < 0) {
                    SetStatusUtf8(shared, "unpause before load failed: " + ErrorText(api, unpause_r));
                }

                const char* crop_value = shared->fill_crop ? "1.0" : "0.0";
                const char* crop_args[] = {"set", "panscan", crop_value, nullptr};
                const int crop_r = api.command(mpv, crop_args);
                BootstrapLog::Line(crop_r < 0 ? L"LoadUrl: panscan FAILED" : L"LoadUrl: panscan OK");

                // Pass the normal YouTube URL to mpv. With ytdl=yes the ytdl_hook
                // handles it automatically; this is less stateful than forcing the
                // ytdl:// pseudo-protocol across repeated loads.
                const char* args[] = {"loadfile", url.c_str(), "replace", nullptr};
                const int r = api.command(mpv, args);
                if (r < 0) {
                    BootstrapLog::Line(L"LoadUrl: loadfile FAILED");
                    SetStatusUtf8(shared, "loadfile failed: " + ErrorText(api, r));
                } else {
                    BootstrapLog::Line(L"LoadUrl: loadfile OK");
                    SetStatus(shared, L"Neue YouTube-URL wird geladen...");
                }
                break;
            }
            case GuildTubeIpc::Command::TogglePause: {
                const char* args[] = {"cycle", "pause", nullptr};
                api.command(mpv, args);
                break;
            }
            case GuildTubeIpc::Command::Stop: {
                const char* args[] = {"stop", nullptr};
                api.command(mpv, args);
                SetStatus(shared, L"Gestoppt.");
                break;
            }
            case GuildTubeIpc::Command::SetVolume: {
                char value[16]{};
                std::snprintf(value, sizeof(value), "%ld", shared->volume);
                const char* args[] = {"set", "volume", value, nullptr};
                api.command(mpv, args);
                break;
            }
            case GuildTubeIpc::Command::SetFillCrop: {
                const char* value = shared->fill_crop ? "1.0" : "0.0";
                const char* args[] = {"set", "panscan", value, nullptr};
                const int r = api.command(mpv, args);
                if (r < 0) SetStatusUtf8(shared, "panscan failed: " + ErrorText(api, r));
                else SetStatus(shared, shared->fill_crop ? L"Bildmodus: Fuellen/Crop." : L"Bildmodus: Einpassen.");
                break;
            }
            case GuildTubeIpc::Command::PlaylistNext: {
                const char* args[] = {"playlist-next", nullptr};
                const int r = api.command(mpv, args);
                if (r < 0) SetStatusUtf8(shared, "playlist-next failed: " + ErrorText(api, r));
                else SetStatus(shared, L"Naechstes Playlist-Video wird geladen...");
                break;
            }
            case GuildTubeIpc::Command::PlaylistPrev: {
                const char* args[] = {"playlist-prev", nullptr};
                const int r = api.command(mpv, args);
                if (r < 0) SetStatusUtf8(shared, "playlist-prev failed: " + ErrorText(api, r));
                else SetStatus(shared, L"Vorheriges Playlist-Video wird geladen...");
                break;
            }
            case GuildTubeIpc::Command::Shutdown:
                running = false;
                break;
            default:
                break;
            }
            last_cmd = seq;
            InterlockedExchange(&shared->handled_command_sequence, seq);
        }

        if (!first_update_logged) {
            BootstrapLog::Line(L"render_context_update FIRST BEGIN");
        }
        const uint64_t flags = api.render_context_update(render);
        if (!first_update_logged) {
            wchar_t buf[128]{};
            swprintf_s(buf, L"render_context_update FIRST OK flags=0x%llX", static_cast<unsigned long long>(flags));
            BootstrapLog::Line(buf);
            first_update_logged = true;
        }
        if ((flags & (1ULL << 0)) != 0) {
            int size[2] = {GuildTubeIpc::kWidth, GuildTubeIpc::kHeight};
            char format[] = "bgr0";
            size_t stride = static_cast<size_t>(GuildTubeIpc::kWidth) * GuildTubeIpc::kBytesPerPixel;
            void* ptr = shared->frame;
            mpv_render_param params[] = {
                {MPV_RENDER_PARAM_SW_SIZE, size},
                {MPV_RENDER_PARAM_SW_FORMAT, format},
                {MPV_RENDER_PARAM_SW_STRIDE, &stride},
                {MPV_RENDER_PARAM_SW_POINTER, ptr},
                {MPV_RENDER_PARAM_INVALID, nullptr},
            };
            if (!first_render_attempt_logged) {
                BootstrapLog::Line(L"render_context_render FIRST BEGIN");
                first_render_attempt_logged = true;
            }
            const int render_result = api.render_context_render(render, params);
            if (render_result >= 0) {
                if (!first_render_success_logged) {
                    BootstrapLog::Line(L"render_context_render FIRST OK");
                    first_render_success_logged = true;
                }
                MemoryBarrier();
                InterlockedIncrement(&shared->frame_sequence);
                SetStatus(shared, L"Spielt. Videoframes kommen aus GuildTubePlayer.exe.");
            } else if (!first_render_success_logged) {
                wchar_t buf[128]{};
                swprintf_s(buf, L"render_context_render FIRST FAIL code=%d", render_result);
                BootstrapLog::Line(buf);
            }
        }

        WaitForSingleObject(command_event, 4);
    }

    BootstrapLog::Line(L"main loop LEAVE; cleanup BEGIN");
    InterlockedExchange(&shared->player_ready, 0);
    InterlockedExchange(&shared->player_alive, 0);
    BootstrapLog::Line(L"render_context_free BEGIN");
    api.render_context_free(render);
    BootstrapLog::Line(L"render_context_free OK; terminate_destroy BEGIN");
    api.terminate_destroy(mpv);
    BootstrapLog::Line(L"terminate_destroy OK; FreeLibrary BEGIN");
    api.Unload();
    BootstrapLog::Line(L"FreeLibrary OK");
    UnmapViewOfFile(shared);
    CloseHandle(mapping);
    CloseHandle(command_event);
    if (host_process) CloseHandle(host_process);
    BootstrapLog::Line(L"Normal shutdown (return 0)");
    BootstrapLog::Close();
    return 0;
}
