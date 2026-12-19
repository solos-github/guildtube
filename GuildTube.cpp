#include "GuildTube.h"
#include "GuildTubeIpc.h"
#include "GuildTubeResources.h"

#include <Windows.h>
#include <shellapi.h>
#include <d3d9.h>
#include <winhttp.h>
#include <wincodec.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace {
    int g_module_anchor = 0;
    constexpr wchar_t kRuntimeBundleVersion[] = L"0.9.8.9";

    // Tiny shutdown trace: the last line in guildtube-terminate.log shows how far the
    // shutdown got before Guild Wars / GWToolbox crashed. Never throws, never blocks.
    std::wstring g_trace_path;

    void Trace(const char* text, const bool truncate = false)
    {
        if (g_trace_path.empty()) return;
        const HANDLE file = CreateFileW(g_trace_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, truncate ? CREATE_ALWAYS : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        char line[256];
        const int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "[%llu] %s\r\n",
            static_cast<unsigned long long>(GetTickCount64()), text);
        DWORD written = 0;
        if (n > 0) WriteFile(file, line, static_cast<DWORD>(n), &written, nullptr);
        CloseHandle(file);
    }

    HMODULE GetPluginModule()
    {
        HMODULE self = nullptr;
        const auto flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
        if (!GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(&g_module_anchor), &self)) {
            return nullptr;
        }
        return self;
    }

    std::filesystem::path GetPluginDirectory()
    {
        const HMODULE self = GetPluginModule();
        if (!self) {
            return {};
        }
        std::wstring path(32768, L'\0');
        const DWORD length = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
        if (!length || length >= path.size()) {
            return {};
        }
        path.resize(length);
        return std::filesystem::path(path).parent_path();
    }

    std::wstring Utf8ToWide(const std::string& value)
    {
        if (value.empty()) return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
        if (n <= 0) return {};
        std::wstring out(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, out.data(), n);
        out.resize(static_cast<size_t>(n - 1));
        return out;
    }

    std::string WideToUtf8(const wchar_t* value)
    {
        if (!value || !*value) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, value, -1, out.data(), n, nullptr, nullptr);
        out.resize(static_cast<size_t>(n - 1));
        return out;
    }

    bool IsYouTubeUrl(const char* url)
    {
        if (!url || !*url) return false;
        std::string lower(url);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("youtube.com/") != std::string::npos || lower.find("youtu.be/") != std::string::npos;
    }

    // Downloads one URL path from an already connected WinHTTP handle (max. 512 KB).
    bool HttpGetBytes(HINTERNET connect, const std::wstring& path, std::vector<uint8_t>& out, const std::atomic<bool>& cancel)
    {
        HINTERNET request = WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!request) return false;
        bool ok = false;
        if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr)) {
            DWORD status = 0;
            DWORD status_size = sizeof(status);
            if (WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX) && status == 200) {
                ok = true;
                while (true) {
                    if (cancel) { ok = false; break; }
                    DWORD available = 0;
                    if (!WinHttpQueryDataAvailable(request, &available)) { ok = false; break; }
                    if (available == 0) break;
                    const size_t old_size = out.size();
                    if (old_size + available > 512u * 1024u) { ok = false; break; }
                    out.resize(old_size + available);
                    DWORD got = 0;
                    if (!WinHttpReadData(request, out.data() + old_size, available, &got)) { ok = false; break; }
                    out.resize(old_size + got);
                }
            }
        }
        WinHttpCloseHandle(request);
        return ok && !out.empty();
    }

    bool IsValidVideoId(const std::string& id)
    {
        if (id.size() != 11) return false;
        for (const char c : id) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) return false;
        }
        return true;
    }

    std::string TrimCopy(const std::string& value)
    {
        const auto first = value.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return {};
        const auto last = value.find_last_not_of(" \t\r\n");
        return value.substr(first, last - first + 1);
    }

    std::vector<std::string> SplitByToken(const std::string& value, const std::string& token)
    {
        std::vector<std::string> parts;
        size_t start = 0;
        while (true) {
            const size_t pos = value.find(token, start);
            if (pos == std::string::npos) {
                parts.push_back(value.substr(start));
                break;
            }
            parts.push_back(value.substr(start, pos - start));
            start = pos + token.size();
        }
        return parts;
    }

    bool IsYouTubePlaylistUrl(const char* url)
    {
        if (!url || !*url) return false;
        std::string lower(url);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("list=") != std::string::npos || lower.find("youtube.com/playlist") != std::string::npos;
    }
}

struct GuildTube::Impl {
    std::filesystem::path plugin_dir;
    std::filesystem::path runtime_dir;
    std::filesystem::path player_exe;

    HANDLE mapping = nullptr;
    HANDLE command_event = nullptr;
    GuildTubeIpc::SharedState* shared = nullptr;
    PROCESS_INFORMATION player_process{};

    IDirect3DTexture9* texture = nullptr;
    IDirect3DDevice9* texture_device = nullptr;
    LONG uploaded_frame_sequence = 0;

    std::array<char, 2048> url{};          // URL that is currently loaded/played
    std::array<char, 2048> input{};        // text field: YouTube URL or search term

    // --- YouTube search (runs yt-dlp.exe from GuildTubeRuntime in a worker thread) ---
    struct SearchResult {
        std::string id;
        std::string title;
        std::string channel;
        std::string duration;
        std::vector<uint8_t> thumb_bytes;              // JPEG from the worker thread, decoded on the UI thread
        IDirect3DTexture9* thumb_tex = nullptr;        // UI thread only
        bool thumb_failed = false;
    };
    static constexpr float kThumbW = 96.0f;
    static constexpr float kThumbH = 54.0f;
    static constexpr int kSearchResultCount = 15;
    static constexpr int kSearchVisibleRows = 6;
    std::mutex search_mutex;                     // guards results, status text and process handle
    std::vector<SearchResult> search_results;
    std::string search_status;
    std::string player_message;                  // last player problem, shown in the idle UI (UI thread only)
    std::vector<IDirect3DTexture9*> dead_textures;   // released at the start of the next Draw (UI thread only)
    IWICImagingFactory* wic = nullptr;
    bool wic_failed = false;
    std::thread search_thread;
    std::atomic<bool> search_running{false};
    std::atomic<bool> search_cancel{false};
    std::atomic<bool> search_finished{true};     // worker thread has left SearchWorker()
    std::atomic<bool> terminating{false};        // GWToolbox called SignalTerminate()
    ULONGLONG terminate_deadline = 0;
    HANDLE search_process = nullptr;
    float volume = 45.0f;
    std::string status = "YouTube-URL eingeben und Play druecken.";

    bool compact_playback_ui = true;
    bool playback_active = false;
    bool playback_paused = false;
    bool playlist_active = false;
    bool fill_crop = true;
    double overlay_visible_until = 0.0;
    double volume_popup_visible_until = 0.0;
    bool fullscreen = false;
    int restore_window_frames = 0;
    bool restore_window_valid = false;
    bool shutdown_requested = false;
    ImVec2 restore_window_pos{80.0f, 80.0f};
    ImVec2 restore_window_size{640.0f, 360.0f};
    ImVec2 video_window_pos{};
    ImVec2 video_window_size{};

    void ShowOverlayFor(const double seconds = 2.0)
    {
        overlay_visible_until = ImGui::GetTime() + seconds;
    }

    void ShowVolumePopupFor(const double seconds = 0.45)
    {
        volume_popup_visible_until = ImGui::GetTime() + seconds;
    }

    void ToggleFullscreen()
    {
        if (!fullscreen) {
            // Remember the exact window geometry immediately before entering
            // fullscreen. This is the state we restore to later.
            restore_window_pos = video_window_pos;
            restore_window_size = video_window_size;
            restore_window_valid = restore_window_size.x > 0.0f && restore_window_size.y > 0.0f;
            restore_window_frames = 0;
            fullscreen = true;
        } else {
            fullscreen = false;
            // Apply the saved geometry for two complete frames. GWToolbox/ImGui
            // can touch window constraints during the transition frame; repeating
            // the exact position and size once more prevents a partial restore.
            restore_window_frames = restore_window_valid ? 2 : 0;
        }
        ShowOverlayFor(1.0);
    }

    ~Impl() { Trace("~Impl begin"); Shutdown(); Trace("~Impl end"); }

    void ResolvePaths()
    {
        plugin_dir = GetPluginDirectory();
        runtime_dir = plugin_dir / L"GuildTubeRuntime";
        player_exe = runtime_dir / L"GuildTubePlayer.exe";
        g_trace_path = (runtime_dir / L"guildtube-terminate.log").wstring();
    }

    bool ExtractResourceFile(const int resource_id, const std::filesystem::path& destination)
    {
        const HMODULE self = GetPluginModule();
        if (!self) {
            status = "GuildTube.dll Modulhandle konnte nicht ermittelt werden.";
            return false;
        }

        const HRSRC resource = FindResourceW(self, MAKEINTRESOURCEW(resource_id), MAKEINTRESOURCEW(10));
        if (!resource) {
            status = "Eingebettete Runtime-Ressource fehlt (" + std::to_string(resource_id) + ").";
            return false;
        }
        const DWORD size = SizeofResource(self, resource);
        const HGLOBAL loaded = LoadResource(self, resource);
        const void* data = loaded ? LockResource(loaded) : nullptr;
        if (!data || !size) {
            status = "Eingebettete Runtime-Ressource ist ungueltig (" + std::to_string(resource_id) + ").";
            return false;
        }

        std::error_code ec;
        std::filesystem::create_directories(destination.parent_path(), ec);
        if (ec) {
            status = "GuildTubeRuntime konnte nicht angelegt werden (" + std::to_string(ec.value()) + ").";
            return false;
        }

        const auto temporary = destination.wstring() + L".tmp";
        HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            status = "Runtime-Datei konnte nicht geschrieben werden (" + std::to_string(GetLastError()) + ").";
            return false;
        }

        DWORD written = 0;
        const BOOL write_ok = WriteFile(file, data, size, &written, nullptr);
        const DWORD write_error = write_ok && written == size ? ERROR_SUCCESS : GetLastError();
        FlushFileBuffers(file);
        CloseHandle(file);

        if (!write_ok || written != size) {
            DeleteFileW(temporary.c_str());
            status = "Runtime-Datei konnte nicht vollstaendig geschrieben werden (" + std::to_string(write_error) + ").";
            return false;
        }

        if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD move_error = GetLastError();
            DeleteFileW(temporary.c_str());
            status = "Runtime-Datei konnte nicht aktiviert werden (" + std::to_string(move_error) + ").";
            return false;
        }
        return true;
    }

    std::wstring ReadRuntimeVersion() const
    {
        std::wifstream file(runtime_dir / L".guildtube-runtime-version");
        std::wstring version;
        std::getline(file, version);
        return version;
    }

    bool WriteRuntimeVersion() const
    {
        std::wofstream file(runtime_dir / L".guildtube-runtime-version", std::ios::trunc);
        if (!file) return false;
        file << kRuntimeBundleVersion;
        return file.good();
    }

    bool EnsureBundledRuntime()
    {
        if (runtime_dir.empty()) {
            status = "Plugin-Verzeichnis konnte nicht ermittelt werden.";
            return false;
        }

        // Create the directory before looking up embedded resources. This makes
        // bootstrap failures visible on disk and avoids the previous behaviour
        // where a missing RCDATA resource resulted in no GuildTubeRuntime folder.
        std::error_code create_ec;
        std::filesystem::create_directories(runtime_dir, create_ec);
        if (create_ec) {
            status = "GuildTubeRuntime konnte nicht angelegt werden (" + std::to_string(create_ec.value()) + ").";
            return false;
        }

        const bool bundle_changed = ReadRuntimeVersion() != kRuntimeBundleVersion;
        struct RuntimeFile {
            int resource_id;
            const wchar_t* filename;
        };
        constexpr RuntimeFile files[] = {
            {IDR_GUILDTUBE_PLAYER, L"GuildTubePlayer.exe"},
            {IDR_GUILDTUBE_LIBMPV, L"libmpv-2.dll"},
            {IDR_GUILDTUBE_YTDLP,  L"yt-dlp.exe"},
            {IDR_GUILDTUBE_DENO,   L"deno.exe"},
        };

        bool extracted_any = false;
        for (const auto& runtime_file : files) {
            const auto destination = runtime_dir / runtime_file.filename;
            if (!bundle_changed && std::filesystem::exists(destination)) {
                continue;
            }
            if (!ExtractResourceFile(runtime_file.resource_id, destination)) {
                return false;
            }
            extracted_any = true;
        }

        if ((bundle_changed || extracted_any) && !WriteRuntimeVersion()) {
            status = "Runtime-Version konnte nicht gespeichert werden.";
            return false;
        }

        if (extracted_any) {
            status = "GuildTubeRuntime wurde automatisch aus GuildTube.dll bereitgestellt.";
        }
        return true;
    }

    bool PlayerRunning() const
    {
        if (!player_process.hProcess) return false;
        return WaitForSingleObject(player_process.hProcess, 0) == WAIT_TIMEOUT;
    }

    void CloseIpc()
    {
        if (shared) {
            UnmapViewOfFile(shared);
            shared = nullptr;
        }
        if (mapping) {
            CloseHandle(mapping);
            mapping = nullptr;
        }
        if (command_event) {
            CloseHandle(command_event);
            command_event = nullptr;
        }
    }

    bool CreateIpc()
    {
        CloseIpc();
        const DWORD pid = GetCurrentProcessId();
        const std::wstring mapping_name = GuildTubeIpc::MappingName(pid);
        const std::wstring event_name = GuildTubeIpc::CommandEventName(pid);

        mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
            static_cast<DWORD>(sizeof(GuildTubeIpc::SharedState)), mapping_name.c_str());
        if (!mapping) {
            status = "Shared Memory konnte nicht erzeugt werden (" + std::to_string(GetLastError()) + ").";
            return false;
        }

        shared = static_cast<GuildTubeIpc::SharedState*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GuildTubeIpc::SharedState)));
        if (!shared) {
            status = "Shared Memory konnte nicht gemappt werden (" + std::to_string(GetLastError()) + ").";
            CloseIpc();
            return false;
        }
        ZeroMemory(shared, sizeof(*shared));
        shared->magic = GuildTubeIpc::kMagic;
        shared->version = GuildTubeIpc::kVersion;
        shared->volume = static_cast<LONG>(volume);
        shared->fill_crop = fill_crop ? 1 : 0;

        command_event = CreateEventW(nullptr, FALSE, FALSE, event_name.c_str());
        if (!command_event) {
            status = "Command-Event konnte nicht erzeugt werden (" + std::to_string(GetLastError()) + ").";
            CloseIpc();
            return false;
        }
        return true;
    }

    bool StartPlayer()
    {
        if (PlayerRunning()) {
            status = "GuildTubePlayer.exe laeuft bereits.";
            return true;
        }
        if (!std::filesystem::exists(player_exe)) {
            status = "Fehlt: GuildTubeRuntime/GuildTubePlayer.exe";
            return false;
        }
        if (!CreateIpc()) return false;

        const DWORD pid = GetCurrentProcessId();
        std::wstring command_line = L"\"" + player_exe.wstring() + L"\" --host-pid " + std::to_wstring(pid);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        ZeroMemory(&player_process, sizeof(player_process));

        std::wstring mutable_cmd = command_line;
        const BOOL ok = CreateProcessW(
            player_exe.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, runtime_dir.c_str(), &si, &player_process);
        if (!ok) {
            status = "GuildTubePlayer.exe konnte nicht gestartet werden (" + std::to_string(GetLastError()) + ").";
            CloseIpc();
            return false;
        }
        status = "GuildTubePlayer gestartet: " + player_exe.string();
        return true;
    }

    void SendCommand(const GuildTubeIpc::Command cmd)
    {
        if (!shared || !command_event || !PlayerRunning()) {
            status = "Externer Player laeuft nicht.";
            return;
        }
        shared->command = static_cast<LONG>(cmd);
        InterlockedIncrement(&shared->command_sequence);
        SetEvent(command_event);
    }

    void SetSearchStatus(const std::string& text)
    {
        std::lock_guard<std::mutex> lock(search_mutex);
        search_status = text;
    }

    void CancelSearch()
    {
        search_cancel = true;
        {
            std::lock_guard<std::mutex> lock(search_mutex);
            if (search_process) TerminateProcess(search_process, 1);
        }
        if (search_thread.joinable()) search_thread.join();
        search_running = false;
        search_finished = true;
        search_cancel = false;
    }

    // Non-blocking part of the shutdown, called from GuildTube::SignalTerminate().
    // Only signals; GWToolbox then polls CanTerminateNow() and finally calls Terminate().
    void BeginTerminate()
    {
        if (terminating.exchange(true)) return;
        Trace("SignalTerminate: BeginTerminate", true);
        terminate_deadline = GetTickCount64() + 4000;
        search_cancel = true;
        {
            std::lock_guard<std::mutex> lock(search_mutex);
            if (search_process) TerminateProcess(search_process, 1);
        }
        if (shared && command_event && PlayerRunning()) {
            SendCommand(GuildTubeIpc::Command::Shutdown);
        }
    }

    bool CanTerminateNow() const
    {
        if (!terminating) return true;
        if (GetTickCount64() >= terminate_deadline) { Trace("CanTerminate: deadline reached"); return true; } // Terminate() forces the rest
        const bool done = search_finished && !PlayerRunning();
        if (done) Trace("CanTerminate: search + player finished");
        return done;
    }

    void SearchWorker(const std::string query, const std::filesystem::path ytdlp_exe, const std::filesystem::path work_dir)
    {
        struct FinishedGuard {
            std::atomic<bool>& flag;
            ~FinishedGuard() { flag = true; }
        } finished_guard{search_finished};
        std::string error_line;
        std::vector<SearchResult> found;
        bool started = false;
        DWORD exit_code = 1;

        // Quotes/backslashes would break the command line quoting; they are irrelevant for a search.
        std::string clean = query;
        for (char& c : clean) {
            if (c == '"' || c == '\\') c = ' ';
        }
        const std::wstring wquery = Utf8ToWide(clean);

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE pipe_read = nullptr, pipe_write = nullptr;
        HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

        if (CreatePipe(&pipe_read, &pipe_write, &sa, 0)) {
            SetHandleInformation(pipe_read, HANDLE_FLAG_INHERIT, 0);

            std::wstring cmd = L"\"" + ytdlp_exe.wstring() + L"\"" +
                L" --ignore-config --no-warnings --no-color --encoding utf-8 --flat-playlist" +
                L" --print \"GTR|~|%(id)s|~|%(title)s|~|%(channel,uploader)s|~|%(duration_string)s\"" +
                L" \"ytsearch" + std::to_wstring(kSearchResultCount) + L":" + wquery + L"\"";

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdInput = nul_in != INVALID_HANDLE_VALUE ? nul_in : nullptr;
            si.hStdOutput = pipe_write;
            si.hStdError = pipe_write;
            PROCESS_INFORMATION pi{};

            if (CreateProcessW(ytdlp_exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                    CREATE_NO_WINDOW, nullptr, work_dir.c_str(), &si, &pi)) {
                started = true;
                CloseHandle(pi.hThread);
                CloseHandle(pipe_write);
                pipe_write = nullptr;
                {
                    std::lock_guard<std::mutex> lock(search_mutex);
                    search_process = pi.hProcess;
                    if (search_cancel) TerminateProcess(pi.hProcess, 1);
                }

                std::string pending;
                char buffer[4096];
                const ULONGLONG deadline = GetTickCount64() + 30000;
                bool timed_out = false;
                const auto handle_line = [&](std::string line) {
                    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                    if (line.empty()) return;
                    if (line.rfind("GTR|~|", 0) == 0) {
                        const auto parts = SplitByToken(line, "|~|");
                        if (parts.size() >= 5 && !parts[1].empty() && parts[1] != "NA") {
                            SearchResult r;
                            r.id = parts[1];
                            r.title = parts[2];
                            r.channel = parts[3] == "NA" ? std::string() : parts[3];
                            r.duration = parts[4] == "NA" ? std::string() : parts[4];
                            found.push_back(std::move(r));
                        }
                    } else {
                        error_line = line.substr(0, 200);
                    }
                };

                while (!search_cancel) {
                    DWORD available = 0;
                    if (!PeekNamedPipe(pipe_read, nullptr, 0, nullptr, &available, nullptr)) break; // pipe closed
                    if (available > 0) {
                        DWORD got = 0;
                        if (!ReadFile(pipe_read, buffer, sizeof(buffer), &got, nullptr) || got == 0) break;
                        pending.append(buffer, got);
                        size_t nl;
                        while ((nl = pending.find('\n')) != std::string::npos) {
                            handle_line(pending.substr(0, nl));
                            pending.erase(0, nl + 1);
                        }
                    } else {
                        if (GetTickCount64() > deadline) { timed_out = true; break; }
                        Sleep(40);
                    }
                }
                if (!pending.empty()) handle_line(pending);

                if (search_cancel || timed_out) TerminateProcess(pi.hProcess, 1);
                WaitForSingleObject(pi.hProcess, 3000);
                GetExitCodeProcess(pi.hProcess, &exit_code);
                if (timed_out) error_line = "Zeitueberschreitung";
                {
                    std::lock_guard<std::mutex> lock(search_mutex);
                    search_process = nullptr;
                }
                CloseHandle(pi.hProcess);
            }
        }
        if (pipe_write) CloseHandle(pipe_write);
        if (pipe_read) CloseHandle(pipe_read);
        if (nul_in && nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);

        if (search_cancel) return; // superseded by a newer search or shutting down

        std::vector<std::string> ids;
        {
            std::lock_guard<std::mutex> lock(search_mutex);
            if (!started) {
                search_status = "yt-dlp.exe konnte nicht gestartet werden.";
            } else if (found.empty()) {
                search_status = exit_code == 0 || error_line.empty()
                    ? "Keine Treffer."
                    : "Suche fehlgeschlagen: " + error_line;
            } else {
                search_status = std::to_string(found.size()) + " Treffer - Klick startet die Wiedergabe.";
                search_results = std::move(found);
                for (const auto& r : search_results) ids.push_back(r.id);
            }
        }
        // The list is visible now; thumbnails are filled in one by one afterwards.
        if (!ids.empty()) DownloadThumbnails(ids);
        search_running = false;
    }

    void DownloadThumbnails(const std::vector<std::string>& ids)
    {
        HINTERNET session = WinHttpOpen(L"GuildTube/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session) return;
        WinHttpSetTimeouts(session, 3000, 3000, 3000, 5000);
        HINTERNET connect = WinHttpConnect(session, L"i.ytimg.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (connect) {
            for (size_t i = 0; i < ids.size() && !search_cancel; ++i) {
                bool ok = false;
                std::vector<uint8_t> bytes;
                if (IsValidVideoId(ids[i])) {
                    const std::wstring path = L"/vi/" + std::wstring(ids[i].begin(), ids[i].end()) + L"/mqdefault.jpg";
                    ok = HttpGetBytes(connect, path, bytes, search_cancel);
                }
                std::lock_guard<std::mutex> lock(search_mutex);
                if (i < search_results.size() && search_results[i].id == ids[i]) {
                    if (ok) search_results[i].thumb_bytes = std::move(bytes);
                    else search_results[i].thumb_failed = true;
                }
            }
            WinHttpCloseHandle(connect);
        }
        WinHttpCloseHandle(session);
    }

    // Decodes a JPEG with WIC into a managed D3D9 texture. UI thread only.
    IDirect3DTexture9* CreateTextureFromJpeg(IDirect3DDevice9* device, const std::vector<uint8_t>& bytes)
    {
        if (!device || bytes.empty() || wic_failed) return nullptr;
        if (!wic) {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); // harmless if COM is already initialised
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
                wic = nullptr;
                wic_failed = true;
                return nullptr;
            }
        }

        IWICStream* stream = nullptr;
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* converter = nullptr;
        IDirect3DTexture9* tex = nullptr;
        bool ok = false;
        do {
            if (FAILED(wic->CreateStream(&stream))) break;
            if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size())))) break;
            if (FAILED(wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) break;
            if (FAILED(decoder->GetFrame(0, &frame))) break;
            if (FAILED(wic->CreateFormatConverter(&converter))) break;
            if (FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                    nullptr, 0.0, WICBitmapPaletteTypeCustom))) break;
            UINT w = 0, h = 0;
            if (FAILED(converter->GetSize(&w, &h)) || !w || !h || w > 1280 || h > 720) break;
            if (FAILED(device->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) || !tex) {
                tex = nullptr;
                break;
            }
            D3DLOCKED_RECT locked{};
            if (FAILED(tex->LockRect(0, &locked, nullptr, 0)) || !locked.pBits) break;
            const HRESULT hr = converter->CopyPixels(nullptr, static_cast<UINT>(locked.Pitch),
                static_cast<UINT>(locked.Pitch) * h, static_cast<BYTE*>(locked.pBits));
            tex->UnlockRect(0);
            ok = SUCCEEDED(hr);
        } while (false);

        if (converter) converter->Release();
        if (frame) frame->Release();
        if (decoder) decoder->Release();
        if (stream) stream->Release();
        if (!ok && tex) {
            tex->Release();
            tex = nullptr;
        }
        return tex;
    }

    // Textures may still be referenced by the draw list of the current frame, so they are
    // only queued here and released at the start of the next Draw() / on shutdown.
    // Call with search_mutex held.
    void RetireResultTexturesLocked()
    {
        for (auto& r : search_results) {
            if (r.thumb_tex) {
                dead_textures.push_back(r.thumb_tex);
                r.thumb_tex = nullptr;
            }
        }
    }

    void ReleaseDeadTextures()
    {
        for (auto* t : dead_textures) {
            if (t) t->Release();
        }
        dead_textures.clear();
    }

    void StartSearch(const std::string& raw_query)
    {
        const std::string query = TrimCopy(raw_query);
        if (query.empty()) {
            CancelSearch();
            std::lock_guard<std::mutex> lock(search_mutex);
            RetireResultTexturesLocked();
            search_results.clear();
            search_status.clear();
            return;
        }
        const auto ytdlp_exe = runtime_dir / L"yt-dlp.exe";
        if (!std::filesystem::exists(ytdlp_exe)) {
            SetSearchStatus("Fehlt: GuildTubeRuntime/yt-dlp.exe");
            return;
        }
        CancelSearch();
        {
            std::lock_guard<std::mutex> lock(search_mutex);
            RetireResultTexturesLocked();
            search_results.clear();
            search_status = "Suche laeuft...";
        }
        search_running = true;
        search_finished = false;
        search_thread = std::thread([this, query, ytdlp_exe] { SearchWorker(query, ytdlp_exe, runtime_dir); });
    }

    void SubmitInput()
    {
        const std::string text = TrimCopy(input.data());
        if (IsYouTubeUrl(text.c_str())) {
            PlayUrl(text);
        } else {
            StartSearch(text);
        }
    }

    void PlayUrl(const std::string& value)
    {
        strncpy_s(url.data(), url.size(), value.c_str(), _TRUNCATE);
        LoadUrl();
    }

    void LoadUrl()
    {
        if (!IsYouTubeUrl(url.data())) {
            status = "Bitte eine youtube.com- oder youtu.be-URL eingeben.";
            return;
        }
        if (!PlayerRunning() && !StartPlayer()) return;
        const std::wstring wurl = Utf8ToWide(url.data());
        if (wurl.empty()) {
            status = "URL konnte nicht in Unicode umgewandelt werden.";
            return;
        }
        wcsncpy_s(shared->url, wurl.c_str(), _TRUNCATE);
        shared->fill_crop = fill_crop ? 1 : 0;
        playlist_active = IsYouTubePlaylistUrl(url.data());
        SendCommand(GuildTubeIpc::Command::LoadUrl);
        playback_active = true;
        playback_paused = false;
        player_message.clear();
        ShowOverlayFor(2.0);
        status = "YouTube wird im externen Player geladen...";
    }

    void OpenInBrowser()
    {
        if (!IsYouTubeUrl(url.data())) {
            status = "Bitte eine youtube.com- oder youtu.be-URL eingeben.";
            return;
        }
        const std::wstring wurl = Utf8ToWide(url.data());
        const HINSTANCE r = ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(r) <= 32) {
            status = "Standardbrowser konnte nicht geoeffnet werden.";
        } else {
            status = "YouTube im Standardbrowser geoeffnet.";
        }
    }

    void SetVolume()
    {
        if (!shared) return;
        shared->volume = static_cast<LONG>(std::clamp(volume, 0.0f, 100.0f));
        SendCommand(GuildTubeIpc::Command::SetVolume);
    }

    void SetFillCrop()
    {
        if (!shared) return;
        shared->fill_crop = fill_crop ? 1 : 0;
        SendCommand(GuildTubeIpc::Command::SetFillCrop);
        ShowOverlayFor(1.5);
    }

    void TogglePause()
    {
        SendCommand(GuildTubeIpc::Command::TogglePause);
        if (PlayerRunning()) {
            playback_paused = !playback_paused;
            ShowOverlayFor(playback_paused ? 3600.0 : 2.0);
        }
    }

    void PlaylistPrevious()
    {
        if (!playback_active) return;
        SendCommand(GuildTubeIpc::Command::PlaylistPrev);
        playback_paused = false;
        ShowOverlayFor(2.0);
    }

    void PlaylistNext()
    {
        if (!playback_active) return;
        SendCommand(GuildTubeIpc::Command::PlaylistNext);
        playback_paused = false;
        ShowOverlayFor(2.0);
    }

    void StopPlayback()
    {
        SendCommand(GuildTubeIpc::Command::Stop);
        playback_active = false;
        playback_paused = false;
        playlist_active = false;
        overlay_visible_until = 0.0;
        volume_popup_visible_until = 0.0;
        fullscreen = false;
        restore_window_frames = 0;
    }

    void ReleaseTexture()
    {
        if (texture) {
            texture->Release();
            texture = nullptr;
        }
        texture_device = nullptr;
    }

    bool EnsureTexture(IDirect3DDevice9* device)
    {
        if (!device) return false;
        if (texture && texture_device == device) return true;
        ReleaseTexture();
        if (FAILED(device->CreateTexture(GuildTubeIpc::kWidth, GuildTubeIpc::kHeight, 1, 0,
            D3DFMT_X8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)) || !texture) {
            status = "D3D9-Videotextur konnte nicht erzeugt werden.";
            return false;
        }
        texture_device = device;
        return true;
    }

    void UploadFrame(IDirect3DDevice9* device)
    {
        if (!shared || !EnsureTexture(device)) return;
        const LONG seq = shared->frame_sequence;
        if (seq == 0 || seq == uploaded_frame_sequence) return;

        D3DLOCKED_RECT locked{};
        if (FAILED(texture->LockRect(0, &locked, nullptr, 0)) || !locked.pBits) return;
        auto* dst = static_cast<uint8_t*>(locked.pBits);
        constexpr size_t src_pitch = static_cast<size_t>(GuildTubeIpc::kWidth) * GuildTubeIpc::kBytesPerPixel;
        for (int y = 0; y < GuildTubeIpc::kHeight; ++y) {
            memcpy(dst + static_cast<size_t>(y) * locked.Pitch,
                shared->frame + static_cast<size_t>(y) * src_pitch, src_pitch);
        }
        texture->UnlockRect(0);
        uploaded_frame_sequence = seq;
    }

    void RefreshStatus()
    {
        if (!shared) return;
        if (shared->status[0]) {
            status = WideToUtf8(shared->status);
        }
        if (player_process.hProcess && !PlayerRunning()) {
            DWORD code = 0;
            GetExitCodeProcess(player_process.hProcess, &code);
            status = "GuildTubePlayer.exe wurde beendet (Exitcode " + std::to_string(code) + ").";
            player_message = status;
            playback_active = false;
            playback_paused = false;
            playlist_active = false;
            overlay_visible_until = 0.0;
            volume_popup_visible_until = 0.0;
            fullscreen = false;
            restore_window_frames = 0;
        }
    }

    enum class OverlayIcon {
        Previous,
        Next,
        Play,
        Pause,
        Stop,
        Browser,
        Volume,
        Fullscreen,
        ExitFullscreen,
        Close,
        Power,
    };

    bool IconButton(const char* id, const OverlayIcon icon, const float size, const char* tooltip)
    {
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const ImVec2 button_size(size, size);
        const bool pressed = ImGui::InvisibleButton(id, button_size);
        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 bg = active ? IM_COL32(255, 55, 55, 255)
            : hovered ? IM_COL32(230, 25, 25, 255)
                      : IM_COL32(185, 0, 0, 235);
        const ImU32 fg = IM_COL32(255, 255, 255, 255);
        const float radius = std::max(3.0f, size * 0.16f);
        dl->AddRectFilled(pos, ImVec2(pos.x + size, pos.y + size), bg, radius);

        const float cx = pos.x + size * 0.5f;
        const float cy = pos.y + size * 0.5f;
        const float u = size / 32.0f;
        switch (icon) {
        case OverlayIcon::Previous:
            dl->AddRectFilled(ImVec2(cx - 8*u, cy - 7*u), ImVec2(cx - 5*u, cy + 7*u), fg, u);
            dl->AddTriangleFilled(ImVec2(cx + 7*u, cy - 8*u), ImVec2(cx + 7*u, cy + 8*u), ImVec2(cx - 5*u, cy), fg);
            break;
        case OverlayIcon::Next:
            dl->AddRectFilled(ImVec2(cx + 5*u, cy - 7*u), ImVec2(cx + 8*u, cy + 7*u), fg, u);
            dl->AddTriangleFilled(ImVec2(cx - 7*u, cy - 8*u), ImVec2(cx - 7*u, cy + 8*u), ImVec2(cx + 5*u, cy), fg);
            break;
        case OverlayIcon::Play:
            dl->AddTriangleFilled(ImVec2(cx - 6*u, cy - 9*u), ImVec2(cx - 6*u, cy + 9*u), ImVec2(cx + 9*u, cy), fg);
            break;
        case OverlayIcon::Pause:
            dl->AddRectFilled(ImVec2(cx - 7*u, cy - 9*u), ImVec2(cx - 2*u, cy + 9*u), fg, u);
            dl->AddRectFilled(ImVec2(cx + 2*u, cy - 9*u), ImVec2(cx + 7*u, cy + 9*u), fg, u);
            break;
        case OverlayIcon::Stop:
            dl->AddRectFilled(ImVec2(cx - 7*u, cy - 7*u), ImVec2(cx + 7*u, cy + 7*u), fg, u);
            break;
        case OverlayIcon::Browser:
            dl->AddRect(ImVec2(cx - 9*u, cy - 6*u), ImVec2(cx + 5*u, cy + 8*u), fg, 2*u, 0, 2*u);
            dl->AddLine(ImVec2(cx - 1*u, cy + 1*u), ImVec2(cx + 9*u, cy - 9*u), fg, 2.2f*u);
            dl->AddLine(ImVec2(cx + 2*u, cy - 9*u), ImVec2(cx + 9*u, cy - 9*u), fg, 2.2f*u);
            dl->AddLine(ImVec2(cx + 9*u, cy - 9*u), ImVec2(cx + 9*u, cy - 2*u), fg, 2.2f*u);
            break;
        case OverlayIcon::Volume:
            dl->AddRectFilled(ImVec2(cx - 9*u, cy - 4*u), ImVec2(cx - 5*u, cy + 4*u), fg, u);
            dl->AddTriangleFilled(ImVec2(cx - 5*u, cy - 5*u), ImVec2(cx - 5*u, cy + 5*u), ImVec2(cx + 1*u, cy + 9*u), fg);
            dl->AddTriangleFilled(ImVec2(cx - 5*u, cy - 5*u), ImVec2(cx + 1*u, cy - 9*u), ImVec2(cx + 1*u, cy + 9*u), fg);
            if (volume > 0.5f) {
                dl->PathArcTo(ImVec2(cx + 1*u, cy), 6*u, -0.75f, 0.75f, 10);
                dl->PathStroke(fg, 0, 1.8f*u);
            }
            if (volume > 55.0f) {
                dl->PathArcTo(ImVec2(cx + 1*u, cy), 10*u, -0.72f, 0.72f, 12);
                dl->PathStroke(fg, 0, 1.8f*u);
            }
            break;
        case OverlayIcon::Fullscreen:
            dl->AddLine(ImVec2(cx - 9*u, cy - 3*u), ImVec2(cx - 9*u, cy - 9*u), fg, 2*u);
            dl->AddLine(ImVec2(cx - 9*u, cy - 9*u), ImVec2(cx - 3*u, cy - 9*u), fg, 2*u);
            dl->AddLine(ImVec2(cx + 3*u, cy - 9*u), ImVec2(cx + 9*u, cy - 9*u), fg, 2*u);
            dl->AddLine(ImVec2(cx + 9*u, cy - 9*u), ImVec2(cx + 9*u, cy - 3*u), fg, 2*u);
            dl->AddLine(ImVec2(cx - 9*u, cy + 3*u), ImVec2(cx - 9*u, cy + 9*u), fg, 2*u);
            dl->AddLine(ImVec2(cx - 9*u, cy + 9*u), ImVec2(cx - 3*u, cy + 9*u), fg, 2*u);
            dl->AddLine(ImVec2(cx + 3*u, cy + 9*u), ImVec2(cx + 9*u, cy + 9*u), fg, 2*u);
            dl->AddLine(ImVec2(cx + 9*u, cy + 9*u), ImVec2(cx + 9*u, cy + 3*u), fg, 2*u);
            break;
        case OverlayIcon::ExitFullscreen:
            dl->AddLine(ImVec2(cx - 9*u, cy - 3*u), ImVec2(cx - 3*u, cy - 3*u), fg, 2*u);
            dl->AddLine(ImVec2(cx - 3*u, cy - 9*u), ImVec2(cx - 3*u, cy - 3*u), fg, 2*u);
            dl->AddLine(ImVec2(cx + 3*u, cy - 3*u), ImVec2(cx + 9*u, cy - 3*u), fg, 2*u);
            dl->AddLine(ImVec2(cx + 3*u, cy - 9*u), ImVec2(cx + 3*u, cy - 3*u), fg, 2*u);
            dl->AddLine(ImVec2(cx - 9*u, cy + 3*u), ImVec2(cx - 3*u, cy + 3*u), fg, 2*u);
            dl->AddLine(ImVec2(cx - 3*u, cy + 3*u), ImVec2(cx - 3*u, cy + 9*u), fg, 2*u);
            dl->AddLine(ImVec2(cx + 3*u, cy + 3*u), ImVec2(cx + 9*u, cy + 3*u), fg, 2*u);
            dl->AddLine(ImVec2(cx + 3*u, cy + 3*u), ImVec2(cx + 3*u, cy + 9*u), fg, 2*u);
            break;
        case OverlayIcon::Close:
            dl->AddLine(ImVec2(cx - 7*u, cy - 7*u), ImVec2(cx + 7*u, cy + 7*u), fg, 2.4f*u);
            dl->AddLine(ImVec2(cx + 7*u, cy - 7*u), ImVec2(cx - 7*u, cy + 7*u), fg, 2.4f*u);
            break;
        case OverlayIcon::Power:
            dl->PathArcTo(ImVec2(cx, cy + 1*u), 8.5f*u, -2.25f, 0.95f, 24);
            dl->PathStroke(fg, 0, 2.5f*u);
            dl->AddLine(ImVec2(cx, cy - 10*u), ImVec2(cx, cy + 1*u), fg, 2.6f*u);
            break;
        }

        if (hovered && tooltip) ImGui::SetTooltip("%s", tooltip);
        return pressed;
    }

    bool DrawVideoOverlay(const ImVec2& image_pos, const ImVec2& image_size, const bool video_hovered, bool* visible)
    {
        if (!playback_active || !compact_playback_ui) return false;

        const double now = ImGui::GetTime();
        // Hover is the primary visibility rule. This intentionally does not depend on
        // playback_paused: controls must appear whenever the pointer is over the
        // video, whether mpv is playing, paused, or simply not producing a new frame.
        const bool show_controls = video_hovered || now < overlay_visible_until || now < volume_popup_visible_until;
        if (!show_controls) return false;

        float control_scale = std::clamp(image_size.x / 420.0f, 0.55f, 1.80f);
        const int button_count = (playlist_active ? 2 : 0) + 3 + 1 + 1 + (visible ? 2 : 0);
        const float raw_width = button_count * (30.0f * control_scale) +
            std::max(0, button_count - 1) * (5.0f * control_scale) + 12.0f * control_scale;
        if (raw_width > image_size.x - 8.0f && raw_width > 0.0f) {
            control_scale *= std::max(0.45f, (image_size.x - 8.0f) / raw_width);
        }
        const float button_size = 30.0f * control_scale;
        const float gap = 5.0f * control_scale;
        const float padding = 6.0f * control_scale;
        const float panel_height = button_size + padding * 2.0f;
        const float margin = 7.0f * control_scale;
        const float panel_width = button_count * button_size + std::max(0, button_count - 1) * gap + padding * 2.0f;
        const ImVec2 panel_pos(
            image_pos.x + std::max(margin, (image_size.x - panel_width) * 0.5f),
            image_pos.y + image_size.y - panel_height - margin);

        ImGui::SetNextWindowPos(panel_pos, ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(panel_width, panel_height), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * control_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 185));
        ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(255, 255, 255, 25));

        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse;

        bool overlay_hovered = false;
        ImVec2 volume_button_min{}, volume_button_max{};
        bool volume_button_hovered = false;
        if (ImGui::Begin("##GuildTubeVideoOverlay", nullptr, flags)) {
            if (playlist_active) {
                if (IconButton("##gt_prev", OverlayIcon::Previous, button_size, "Vorheriges Video")) PlaylistPrevious();
                ImGui::SameLine();
                if (IconButton("##gt_next", OverlayIcon::Next, button_size, "Naechstes Video")) PlaylistNext();
                ImGui::SameLine();
            }

            if (IconButton("##gt_pause", playback_paused ? OverlayIcon::Play : OverlayIcon::Pause,
                    button_size, playback_paused ? "Weiter" : "Pause")) {
                TogglePause();
            }
            ImGui::SameLine();
            if (IconButton("##gt_stop", OverlayIcon::Stop, button_size, "Stop")) StopPlayback();
            ImGui::SameLine();
            if (IconButton("##gt_browser", OverlayIcon::Browser, button_size, "Im Browser oeffnen")) {
                OpenInBrowser();
                ShowOverlayFor(2.0);
            }

            ImGui::SameLine();
            IconButton("##gt_volume", OverlayIcon::Volume, button_size, "Lautstaerke");
            volume_button_min = ImGui::GetItemRectMin();
            volume_button_max = ImGui::GetItemRectMax();
            volume_button_hovered = ImGui::IsItemHovered();
            if (volume_button_hovered || ImGui::IsItemActive()) ShowVolumePopupFor();

            ImGui::SameLine();
            if (IconButton("##gt_fullscreen", fullscreen ? OverlayIcon::ExitFullscreen : OverlayIcon::Fullscreen,
                    button_size, fullscreen ? "Vollbild verlassen" : "Vollbild")) {
                ToggleFullscreen();
            }

            if (visible) {
                ImGui::SameLine();
                if (IconButton("##gt_close", OverlayIcon::Close, button_size, "In den Hintergrund")) {
                    *visible = false;
                }
                ImGui::SameLine();
                if (IconButton("##gt_power", OverlayIcon::Power, button_size, "GuildTube beenden")) {
                    // Never release the D3D texture from inside an ImGui draw pass. The texture
                    // is still referenced by the current frame's ImDrawList and freeing it here
                    // can crash the D3D9 backend. Hide immediately and perform the real shutdown
                    // from GuildTube::Update() on the next frame.
                    shutdown_requested = true;
                    playback_active = false;
                    playback_paused = false;
                    playlist_active = false;
                    fullscreen = false;
                    restore_window_frames = 0;
                    overlay_visible_until = 0.0;
                    volume_popup_visible_until = 0.0;
                    *visible = false;
                }
            }

            overlay_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) || ImGui::IsAnyItemActive();
            if (overlay_hovered) ShowOverlayFor(0.75);
        }
        ImGui::End();

        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);

        const bool show_volume = volume_button_hovered || now < volume_popup_visible_until;
        if (show_volume) {
            const float popup_width = std::max(34.0f * control_scale, button_size);
            const float slider_height = 104.0f * control_scale;
            const float popup_height = slider_height + padding * 2.0f;
            const ImVec2 popup_pos(
                volume_button_min.x + (button_size - popup_width) * 0.5f,
                panel_pos.y - popup_height - 3.0f * control_scale);

            ImGui::SetNextWindowPos(popup_pos, ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(popup_width, popup_height), ImGuiCond_Always);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 5.0f * control_scale);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 205));
            ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(65, 65, 65, 245));
            ImGui::PushStyleColor(ImGuiCol_SliderGrab, IM_COL32(220, 0, 0, 255));
            ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, IM_COL32(255, 40, 40, 255));
            if (ImGui::Begin("##GuildTubeVolumePopup", nullptr, flags)) {
                const float slider_width = std::max(12.0f * control_scale, popup_width - padding * 2.0f);
                if (ImGui::VSliderFloat("##gt_volume_vertical", ImVec2(slider_width, slider_height),
                        &volume, 0.0f, 100.0f, "%.0f%%")) {
                    SetVolume();
                    ShowVolumePopupFor(0.8);
                    ShowOverlayFor(0.8);
                }
                if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) || ImGui::IsAnyItemActive()) {
                    ShowVolumePopupFor();
                    ShowOverlayFor(0.75);
                    overlay_hovered = true;
                }
            }
            ImGui::End();
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(2);
        }

        return overlay_hovered;
    }

    void DrawVideo(IDirect3DDevice9* device, const bool compact_now, bool* visible)
    {
        UploadFrame(device);
        ImVec2 available = ImGui::GetContentRegionAvail();
        if (available.x < 32.0f || available.y < 32.0f) {
            ImGui::Dummy(ImVec2(1, 1));
            return;
        }

        float width = available.x;
        // In compact playback mode the video is the window. Always consume the
        // complete available client area, even when the user resizes GuildTube
        // to a very small or non-16:9 shape. The UV crop below preserves the
        // source aspect ratio instead of exposing the ImGui window background.
        float height = (fullscreen || compact_now) ? available.y : width * 9.0f / 16.0f;
        if (!fullscreen && !compact_now && height > available.y) {
            height = available.y;
            width = height * 16.0f / 9.0f;
        }

        const float offset_x = (fullscreen || compact_now) ? 0.0f : std::max(0.0f, (available.x - width) * 0.5f);
        if (offset_x > 0.0f) {
            ImGui::Dummy(ImVec2(offset_x, 0.0f));
            ImGui::SameLine(0.0f, 0.0f);
        }
        const ImVec2 image_pos = ImGui::GetCursorScreenPos();
        const ImVec2 image_size(width, height);

        ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
        // Fullscreen and compact playback both fill the window. Crop the
        // texture coordinates to keep 16:9 without stretching when the user
        // resizes the window to another aspect ratio.
        if ((fullscreen || compact_now) && width > 0.0f && height > 0.0f) {
            constexpr float source_aspect = 16.0f / 9.0f;
            const float target_aspect = width / height;
            if (target_aspect < source_aspect) {
                const float visible_fraction = target_aspect / source_aspect;
                const float crop = (1.0f - visible_fraction) * 0.5f;
                uv0.x = crop;
                uv1.x = 1.0f - crop;
            } else if (target_aspect > source_aspect) {
                const float visible_fraction = source_aspect / target_aspect;
                const float crop = (1.0f - visible_fraction) * 0.5f;
                uv0.y = crop;
                uv1.y = 1.0f - crop;
            }
        }

        if (texture && uploaded_frame_sequence != 0) {
            ImGui::Image((ImTextureID)(intptr_t)texture, image_size, uv0, uv1);
        } else {
            const ImVec2 br(image_pos.x + width, image_pos.y + height);
            ImGui::GetWindowDrawList()->AddRectFilled(image_pos, br, IM_COL32(5, 5, 5, 255));
            const char* text = PlayerRunning() ? "Warte auf Videoframe..." : "Externer Player nicht gestartet";
            const ImVec2 ts = ImGui::CalcTextSize(text);
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(image_pos.x + std::max(0.0f, (width - ts.x) * 0.5f),
                       image_pos.y + std::max(0.0f, (height - ts.y) * 0.5f)),
                IM_COL32(230, 230, 230, 255), text);
            ImGui::Dummy(image_size);
        }

        const ImVec2 image_max(image_pos.x + image_size.x, image_pos.y + image_size.y);
        // Test against the actual video rectangle and deliberately ignore ImGui's
        // current clipping/window hover ownership. This remains reliable when mpv
        // is paused and when our separate overlay window was visible in the
        // preceding frame.
        const bool video_hovered = ImGui::IsMouseHoveringRect(image_pos, image_max, false);
        if (video_hovered) ShowOverlayFor(0.75);
        DrawVideoOverlay(image_pos, image_size, video_hovered, visible);
    }

    void DrawNormalControls(IDirect3DDevice9* device)
    {
        // Idle UI is intentionally reduced to one URL field.
        // Pressing Enter is the only way to start playback.
        ImGui::SetNextItemWidth(-1.0f);
        const bool enter = ImGui::InputTextWithHint(
            "##youtube_url", "YouTube-URL oder Suchbegriff + Enter", input.data(), input.size(),
            ImGuiInputTextFlags_EnterReturnsTrue);
        if (enter) {
            SubmitInput();
        }
        DrawSearchResults(device);
    }

    float SearchRowHeight() const
    {
        return kThumbH + 4.0f;
    }

    // Extra window height needed below the input field for the status line and result list.
    float SearchPanelHeight()
    {
        std::lock_guard<std::mutex> lock(search_mutex);
        float height = 0.0f;
        if (!player_message.empty()) {
            height += ImGui::GetStyle().ItemSpacing.y + ImGui::GetTextLineHeight();
        }
        if (!search_status.empty()) {
            height += ImGui::GetStyle().ItemSpacing.y + ImGui::GetTextLineHeight();
        }
        if (!search_results.empty()) {
            const int rows = std::min<int>(static_cast<int>(search_results.size()), kSearchVisibleRows);
            height += ImGui::GetStyle().ItemSpacing.y + rows * SearchRowHeight() + 2.0f;
        }
        return height;
    }

    void DrawSearchResults(IDirect3DDevice9* device)
    {
        int clicked_index = -1;
        std::string clicked_id;
        if (!player_message.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", player_message.c_str());
        }
        {
            std::lock_guard<std::mutex> lock(search_mutex);
            if (!search_status.empty()) {
                ImGui::TextDisabled("%s", search_status.c_str());
            }
            if (search_results.empty()) return;

            const float row_h = SearchRowHeight();
            const int rows = std::min<int>(static_cast<int>(search_results.size()), kSearchVisibleRows);
            if (ImGui::BeginChild("##gt_results", ImVec2(0.0f, rows * row_h + 2.0f), false)) {
                const float text_h = ImGui::GetTextLineHeight();
                int decoded_this_frame = 0;
                for (size_t i = 0; i < search_results.size(); ++i) {
                    SearchResult& r = search_results[i];
                    ImGui::PushID(static_cast<int>(i));
                    const ImVec2 p0 = ImGui::GetCursorScreenPos();
                    const float row_w = ImGui::GetContentRegionAvail().x;
                    if (ImGui::Selectable("##row", false, 0, ImVec2(0.0f, row_h - 2.0f))) {
                        clicked_index = static_cast<int>(i);
                        clicked_id = r.id;
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", r.title.c_str());

                    std::string sub = r.channel;
                    if (!r.duration.empty()) sub += sub.empty() ? r.duration : "  -  " + r.duration;
                    // Decode at most a few thumbnails per frame, and only for rows that are on screen.
                    if (!r.thumb_tex && !r.thumb_bytes.empty() && decoded_this_frame < 3 &&
                        ImGui::IsRectVisible(p0, ImVec2(p0.x + row_w, p0.y + row_h))) {
                        r.thumb_tex = CreateTextureFromJpeg(device, r.thumb_bytes);
                        if (!r.thumb_tex) r.thumb_failed = true;
                        r.thumb_bytes.clear();
                        r.thumb_bytes.shrink_to_fit();
                        ++decoded_this_frame;
                    }

                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const ImVec2 th0(p0.x + 2.0f, p0.y + 1.0f);
                    const ImVec2 th1(th0.x + kThumbW, th0.y + kThumbH);
                    if (r.thumb_tex) {
                        dl->AddImage((ImTextureID)(intptr_t)r.thumb_tex, th0, th1);
                    } else {
                        dl->AddRectFilled(th0, th1, IM_COL32(40, 40, 40, 255));
                    }

                    const float tx = p0.x + kThumbW + 10.0f;
                    const float tw = std::max(20.0f, row_w - kThumbW - 12.0f);
                    dl->PushClipRect(ImVec2(tx, p0.y), ImVec2(tx + tw, p0.y + row_h - 2.0f), true);
                    dl->PushClipRect(ImVec2(tx, p0.y), ImVec2(tx + tw, p0.y + text_h * 2.0f + 2.0f), true);
                    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(tx, p0.y + 1.0f),
                        IM_COL32(240, 240, 240, 255), r.title.c_str(), nullptr, tw);
                    dl->PopClipRect();
                    dl->AddText(ImVec2(tx, p0.y + text_h * 2.0f + 4.0f), IM_COL32(150, 150, 150, 255), sub.c_str());
                    dl->PopClipRect();
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
        }
        // Start playback outside the lock: this may launch the player process.
        if (clicked_index >= 0 && !clicked_id.empty()) {
            PlayUrl("https://www.youtube.com/watch?v=" + clicked_id);
        }
    }

    void Draw(IDirect3DDevice9* device, bool* visible)
    {
        if (terminating) return;
        ReleaseDeadTextures();
        const bool compact_now = compact_playback_ui && playback_active;
        if (compact_now && fullscreen) {
            // Fullscreen must follow the actual Guild Wars client area. The D3D9
            // viewport can be temporarily changed by rendering code and therefore
            // is not a reliable source for the game-window size. Query the HWND used
            // to create the D3D device and take its Win32 client rectangle instead.
            ImVec2 fullscreen_pos(0.0f, 0.0f);
            ImVec2 fullscreen_size = ImGui::GetIO().DisplaySize;
            bool have_client_rect = false;

            if (device) {
                D3DDEVICE_CREATION_PARAMETERS creation{};
                if (SUCCEEDED(device->GetCreationParameters(&creation)) && creation.hFocusWindow) {
                    RECT client{};
                    if (GetClientRect(creation.hFocusWindow, &client)) {
                        const LONG client_w = client.right - client.left;
                        const LONG client_h = client.bottom - client.top;
                        if (client_w > 0 && client_h > 0) {
                            fullscreen_size = ImVec2(static_cast<float>(client_w), static_cast<float>(client_h));
                            have_client_rect = true;
                        }
                    }
                }
            }

            // Fallback only: if the HWND/client rect could not be queried, use the
            // current D3D viewport before falling back to ImGui DisplaySize.
            if (!have_client_rect && device) {
                D3DVIEWPORT9 viewport{};
                if (SUCCEEDED(device->GetViewport(&viewport)) && viewport.Width > 0 && viewport.Height > 0) {
                    fullscreen_pos = ImVec2(static_cast<float>(viewport.X), static_cast<float>(viewport.Y));
                    fullscreen_size = ImVec2(static_cast<float>(viewport.Width), static_cast<float>(viewport.Height));
                }
            }

            ImGui::SetNextWindowPos(fullscreen_pos, ImGuiCond_Always);
            ImGui::SetNextWindowSize(fullscreen_size, ImGuiCond_Always);
        } else if (compact_now && restore_window_frames > 0 && restore_window_valid) {
            ImGui::SetNextWindowPos(restore_window_pos, ImGuiCond_Always);
            ImGui::SetNextWindowSize(restore_window_size, ImGuiCond_Always);
        } else {
            // Important: do not issue another SetNextWindowSize() after the
            // fullscreen/restore size above. SetNextWindowSize stores only one
            // pending size value for the upcoming Begin(); a later FirstUseEver
            // call would replace the fullscreen size and, for an existing window,
            // then be ignored. That produced the old "moves to 0,0 but keeps its
            // previous size" behaviour.
            ImGui::SetNextWindowSize(ImVec2(640, 500), ImGuiCond_FirstUseEver);
        }

        ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoScrollbar;
        if (compact_now) {
            // During playback the window becomes the video itself: no title bar,
            // no padding, no grey/black ImGui chrome around it.
            window_flags |= ImGuiWindowFlags_NoTitleBar;
            if (fullscreen) window_flags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        }

        if (!ImGui::Begin("GuildTube", visible, window_flags)) {
            ImGui::End();
            if (compact_now) ImGui::PopStyleVar(3);
            return;
        }

        RefreshStatus();
        const bool compact_after_refresh = compact_playback_ui && playback_active;
        video_window_pos = ImGui::GetWindowPos();
        video_window_size = ImGui::GetWindowSize();

        if (compact_after_refresh) {
            // Do not force a 16:9 ImGui window height here. The user may resize
            // GuildTube freely; DrawVideo fills the entire client area and crops
            // the 16:9 texture as required. This avoids exposed ImGui background
            // at tiny window sizes.
            DrawVideo(device, true, visible);
        } else {
            // Before playback GuildTube is just the title bar + URL field.
            const ImVec2 current_size = ImGui::GetWindowSize();
            const float wanted_height = ImGui::GetFrameHeightWithSpacing() +
                ImGui::GetStyle().WindowPadding.y * 2.0f + ImGui::GetFrameHeight() + SearchPanelHeight();
            if (fabsf(current_size.y - wanted_height) > 1.0f) {
                ImGui::SetWindowSize(ImVec2(std::max(320.0f, current_size.x), wanted_height), ImGuiCond_Always);
            }
            DrawNormalControls(device);
        }
        ImGui::End();
        if (!fullscreen && restore_window_frames > 0) {
            --restore_window_frames;
        }
        if (compact_now) ImGui::PopStyleVar(3);
    }

    void ProcessDeferredShutdown()
    {
        if (terminating) return;
        if (!shutdown_requested) return;
        shutdown_requested = false;
        Shutdown();
    }

    void Shutdown()
    {
        Trace("Shutdown: begin");
        CancelSearch();
        Trace("Shutdown: search cancelled");
        {
            std::lock_guard<std::mutex> lock(search_mutex);
            RetireResultTexturesLocked();
            search_results.clear();
            search_status.clear();
        }
        ReleaseDeadTextures();
        Trace("Shutdown: thumbnail textures released");
        if (wic) {
            wic->Release();
            wic = nullptr;
        }
        Trace("Shutdown: WIC released");
        if (shared && PlayerRunning()) {
            SendCommand(GuildTubeIpc::Command::Shutdown);
            WaitForSingleObject(player_process.hProcess, 1500);
            // Never leave the helper behind when the plugin is unloaded.
            if (PlayerRunning()) TerminateProcess(player_process.hProcess, 0);
        }
        if (player_process.hThread) CloseHandle(player_process.hThread);
        if (player_process.hProcess) CloseHandle(player_process.hProcess);
        ZeroMemory(&player_process, sizeof(player_process));
        Trace("Shutdown: player handles closed");
        CloseIpc();
        Trace("Shutdown: IPC closed");
        ReleaseTexture();
        Trace("Shutdown: end");
    }
};

DLLAPI ToolboxPlugin* ToolboxPluginInstance()
{
    static GuildTube instance;
    return &instance;
}

GuildTube::GuildTube() : impl_(std::make_unique<Impl>()) {}
GuildTube::~GuildTube()
{
    Trace("~GuildTube");
}

void GuildTube::Initialize(ImGuiContext* ctx, const ImGuiAllocFns allocator_fns, const HMODULE toolbox_dll)
{
    ToolboxUIPlugin::Initialize(ctx, allocator_fns, toolbox_dll);
    impl_->ResolvePaths();
    impl_->EnsureBundledRuntime();
}

void GuildTube::SignalTerminate()
{
    // Destruction chain of GWToolbox: SignalTerminate -> (CanTerminate) -> Terminate -> destructor.
    // Only signal here and never block the game thread; Terminate() does the final cleanup.
    impl_->BeginTerminate();
    Trace("SignalTerminate: before ToolboxUIPlugin::SignalTerminate");
    ToolboxUIPlugin::SignalTerminate();
    Trace("SignalTerminate: end");
}

bool GuildTube::CanTerminate()
{
    static bool first_call = true;
    if (first_call) {
        first_call = false;
        Trace("CanTerminate: first call");
    }
    // Always ready: SignalTerminate has already told the player and the search thread to stop,
    // Terminate() waits for them (a few hundred ms at most) and cleans up.
    return true;
}

void GuildTube::Terminate()
{
    Trace("Terminate: begin");
    impl_->Shutdown();
    ToolboxUIPlugin::Terminate();
    Trace("Terminate: end");
}

void GuildTube::Update(float)
{
    impl_->ProcessDeferredShutdown();
}

void GuildTube::Draw(IDirect3DDevice9* device)
{
    impl_->Draw(device, GetVisiblePtr());
}
