/*
 * USB Cart Mounter: Ultrahand overlay (sysNAND, stock Atmosphère, supported USB drives).
 *
 * Lists the .nsp games on supported USB drives (through the cm_usb sysmodule) and inserts the selected
 * one as a virtual game card: cm_usb builds the card and imports the tickets, the patched FS
 * (hekate kip1=) presents it to HOME like an inserted cartridge, reading it from the drive.
 *
 * UI code (two-row game list, details page, word wrap, on/off toggle) comes from CartMount v1.
 * Never swapTo/changeTo inside an element's listener (v1 trap 17): set a flag, act in update().
 */
#define TESLA_INIT_IMPL
#include <tesla.hpp>
#include <string>
#include <vector>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <sys/stat.h>
#include <cctype>
#include <cstdlib>
#include <atomic>

#include "usbcart_ipc.h"
#include "usbcart_image_path.h"
#include "usbcart_game_cache.hpp"
#include "usbcart_boot_status.h"

namespace {

    /* ------------------------------------------------------------------ */
    /* Helpers (from CartMount v1)                                         */
    /* ------------------------------------------------------------------ */

    std::string FormatSize(u64 size) {
        char buf[32];
        if (size >= (1ull << 30)) std::snprintf(buf, sizeof(buf), "%.2f GB", size / double(1ull << 30));
        else                      std::snprintf(buf, sizeof(buf), "%.1f MB", size / double(1ull << 20));
        return buf;
    }

    std::string BaseName(const std::string &p) {
        const auto pos = p.find_last_of('/');
        return pos == std::string::npos ? p : p.substr(pos + 1);
    }

    std::string JoinPath(const std::string &dir, const std::string &name) {
        if (!dir.empty() && dir.back() == '/') return dir + name;
        return dir + "/" + name;
    }

    /* "[0100ABF008968000]" anywhere in the name. */
    bool TitleIdFromName(const char *name, u64 *out) {
        for (const char *p = std::strchr(name, '['); p != nullptr; p = std::strchr(p + 1, '[')) {
            u64 v = 0;
            int i = 0;
            for (; i < 16; i++) {
                const char c = p[1 + i];
                int h = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                if (h < 0) break;
                v = (v << 4) | (u64)h;
            }
            if (i == 16 && p[17] == ']') { *out = v; return true; }
        }
        return false;
    }

    /* Display name: no extension, no [..] / (..) tags. */
    std::string DisplayName(const char *file) {
        UsbCartImageName parsed;
        if (usbcartImageName(file, &parsed)) file = parsed.image_name;
        std::string out;
        int depth = 0;
        for (const char *p = file; *p; p++) {
            if (*p == '[' || *p == '(') { depth++; continue; }
            if (*p == ']' || *p == ')') { if (depth) depth--; continue; }
            if (depth == 0) out += *p;
        }
        const auto dot = out.find_last_of('.');
        if (dot != std::string::npos) out.erase(dot);
        while (!out.empty() && out.back() == ' ') out.pop_back();
        while (!out.empty() && out.front() == ' ') out.erase(0, 1);
        return out.empty() ? std::string(file) : out;
    }

    /* Word-wraps text into at most max_lines lines of max_w pixels; the last line gets "..." if it still does not fit.
       Words longer than a line (paths) are broken at any character. */
    std::vector<std::string> WrapText(tsl::gfx::Renderer *r, const std::string &text, u32 size, s32 max_w, size_t max_lines) {
        auto width = [&](const std::string &t) { return (s32)r->getTextDimensions(t, false, size).first; };
        auto utf8_back = [](const std::string &l) {
            size_t n = l.size() - 1;
            while (n > 0 && (static_cast<unsigned char>(l[n]) & 0xC0) == 0x80) n--;
            return n;
        };
        std::vector<std::string> lines;
        std::string rest = text;
        while (!rest.empty() && lines.size() < max_lines) {
            if (width(rest) <= max_w) { lines.push_back(rest); rest.clear(); break; }
            if (lines.size() + 1 == max_lines) {
                std::string l = rest;
                while (!l.empty() && width(l + "...") > max_w) l.erase(utf8_back(l));
                lines.push_back(l + "...");
                rest.clear();
                break;
            }
            /* Longest prefix that fits, preferring to break after a space, '/' or '_'. */
            size_t fit = 0;
            for (size_t i = 1; i <= rest.size(); i++) {
                if (i < rest.size() && (static_cast<unsigned char>(rest[i]) & 0xC0) == 0x80) continue;
                if (width(rest.substr(0, i)) > max_w) break;
                fit = i;
            }
            if (fit == 0) fit = 1;
            size_t cut = fit;
            for (size_t i = fit; i > fit / 2; i--) {
                const char c = rest[i - 1];
                if (c == ' ' || c == '/' || c == '_' || c == '-') { cut = i; break; }
            }
            std::string l = rest.substr(0, cut);
            while (!l.empty() && l.back() == ' ') l.pop_back();
            lines.push_back(l);
            rest.erase(0, cut);
            while (!rest.empty() && rest.front() == ' ') rest.erase(0, 1);
        }
        if (lines.empty()) lines.push_back(text);
        return lines;
    }

    /* Two-row game entry: the full name wraps over up to two lines using the whole width
       of the overlay, with the format/size/status on a smaller line underneath. */
    class GameListItem : public tsl::elm::ListItem {
    public:
        GameListItem(const std::string &name, const std::string &info, bool contentName = false) : tsl::elm::ListItem(name, info), m_contentName(contentName) {
            m_listItemHeight = 96;
        }

        void setValue(const std::string &value) { m_value = value; }
        void setName(const std::string &name) {
            if (name == m_text_clean) return;
            m_text_clean = name;
            m_lines.clear();
        }

        virtual void draw(tsl::gfx::Renderer *renderer) override {
            if (m_touched && Element::getInputMode() == tsl::InputMode::Touch)
                renderer->drawRect(this->getX() + 4, this->getY(), this->getWidth() - 8, this->getHeight(), a(tsl::clickColor));
            if (m_lines.empty()) Wrap(renderer);
            const tsl::Color nameColor = (m_contentName || m_focused) ? tsl::selectedTextColor : tsl::defaultTextColor;
            const s32 x = this->getX() + 19;
            s32 y = this->getY() + (m_lines.size() == 1 ? 38 : 28);
            for (const auto &l : m_lines) {
                renderer->drawString(l, false, x, y, kNameSize, a(nameColor));
                y += 26;
            }
            renderer->drawString(m_value, false, x, this->getY() + this->getHeight() - 14, 16, a(tsl::sectionTextColor));
        }

        virtual void layout(u16 parentX, u16 parentY, u16 parentWidth, u16 parentHeight) override {
            this->setBoundaries(this->getX() + 3, this->getY(), this->getWidth() + 9, m_listItemHeight);
            m_lines.clear();
        }

    private:
        static constexpr u32 kNameSize = 21;
        bool m_contentName;
        std::vector<std::string> m_lines;

        void Wrap(tsl::gfx::Renderer *r) {
            m_lines = WrapText(r, m_text_clean, kNameSize, this->getWidth() - 38, 2);
        }
    };

    /* ------------------------------------------------------------------ */
    /* cm:usb client (from CartMount v1) + USB Cart Mounter commands     */
    /* ------------------------------------------------------------------ */

    thread_local TipcService *g_scan_sm = nullptr;
    std::atomic<bool> g_scan_cancel{false}, g_scan_done{false};
    bool HasService(const char *name) {
        /* Atmosphère sm extension 65100 (AtmosphereHasService) over TIPC: never blocks. */
        const SmServiceName sn = smEncodeName(name);
        u8 has = 0;
        if (R_FAILED(tipcDispatchInOut(g_scan_sm ? g_scan_sm : smGetServiceSessionTipc(), 65100, sn, has))) return false;
        return has != 0;
    }

    class Session {
        private:
            Service m_s{};
            bool m_ok = false;
        public:
            explicit Session(const char *name) {
                if (!HasService(name)) return;
                if (g_scan_sm) {
                    Handle handle = INVALID_HANDLE;
                    const SmServiceName sn = smEncodeName(name);
                    Result rc = tipcDispatchIn(g_scan_sm, 1, sn,
                        .out_handle_attrs = {SfOutHandleAttr_HipcMove}, .out_handles = &handle);
                    if (R_SUCCEEDED(rc)) { serviceCreate(&m_s, handle); m_ok = true; }
                } else m_ok = R_SUCCEEDED(smGetService(&m_s, name));
            }
            ~Session() { if (m_ok) serviceClose(&m_s); }
            bool ok() const { return m_ok; }
            Service *get() { return &m_s; }
    };

    constexpr Result NotRunning = MAKERESULT(Module_Libnx, LibnxError_NotFound);

    Result UsbListDevices(std::vector<CmUsbDevice> &out) {
        Session s(CM_USB_SERVICE_NAME);
        if (!s.ok()) return NotRunning;
        out.resize(16);
        u32 count = 0;
        Result rc = serviceDispatchOut(s.get(), CmUsbCmd_ListDevices, count,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
            .buffers      = { { out.data(), out.size() * sizeof(CmUsbDevice) } },
        );
        out.resize(R_SUCCEEDED(rc) ? std::min<u32>(count, 16) : 0);
        return rc;
    }

    Result UsbReadDirectory(const std::string &path, std::vector<CmDirEntry> &out) {
        Session s(CM_USB_SERVICE_NAME);
        if (!s.ok()) return NotRunning;
        out.clear();
        // The server accepts the output-buffer capacity. Larger pages avoid
        // re-enumerating a large directory for every 64 entries.
        constexpr u32 Chunk = 256;
        std::vector<CmDirEntry> buf(Chunk);
        u32 offset = 0;
        while (true) {
            struct { u32 count; u32 total; } res = {};
            Result rc = serviceDispatchInOut(s.get(), CmUsbCmd_ReadDirectory, offset, res,
                .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                .buffers      = { { path.c_str(), path.size() + 1 }, { buf.data(), buf.size() * sizeof(CmDirEntry) } },
            );
            if (R_FAILED(rc)) return rc;
            for (u32 i = 0; i < res.count; i++) out.push_back(buf[i]);
            if (g_scan_sm && g_scan_cancel.load()) return 0;
            offset += res.count;
            if (res.count == 0 || offset >= res.total || out.size() >= 2000) break;
        }
        return 0;
    }

    Result UsbCartGetStatus(UsbCartCardStatus *out) {
        Session s(CM_USB_SERVICE_NAME);
        if (!s.ok()) return NotRunning;
        return serviceDispatch(s.get(), UsbCartCmd_GetCardStatus,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
            .buffers      = { { out, sizeof(*out) } },
        );
    }

    Result UsbStartGameScan(bool sdSource, bool force) {
        Session s(CM_USB_SERVICE_NAME);
        if (!s.ok()) return NotRunning;
        const u32 source = (sdSource ? UsbCartScan_SourceSd : 0u) | (force ? UsbCartScan_Force : 0u);
        return serviceDispatchIn(s.get(), UsbCartCmd_StartGameScan, source);
    }
    Result UsbGetGameScan(UsbCartGameScanStatus *out) {
        Session s(CM_USB_SERVICE_NAME);
        if (!s.ok()) return NotRunning;
        return serviceDispatchOut(s.get(), UsbCartCmd_GetGameScan, *out);
    }
    bool BackgroundScanRunning(bool sdSource) {
        UsbCartGameScanStatus status{};
        return R_SUCCEEDED(UsbGetGameScan(&status)) && status.version == 1 &&
               status.state == UsbCartScan_Running && status.sd_source == (sdSource ? 1u : 0u);
    }

    Result UsbCartInsert(const std::string &path, UsbCartCardStatus *out) {
        Session s(CM_USB_SERVICE_NAME);
        if (!s.ok()) return NotRunning;
        return serviceDispatch(s.get(), UsbCartCmd_Insert,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
            .buffers      = { { path.c_str(), path.size() + 1 }, { out, sizeof(*out) } },
        );
    }

    Result UsbCartEject() {
        Session s(CM_USB_SERVICE_NAME);
        if (!s.ok()) return NotRunning;
        return serviceDispatch(s.get(), UsbCartCmd_Eject);
    }

    /* On/off (from v1): off stops cm_usb so the drive is free for DBI etc.; on starts it again through pm. */
    bool UsbRunning() { return HasService(CM_USB_SERVICE_NAME); }

    Result StopUsb() {
        Result rc = pmshellInitialize();
        if (R_FAILED(rc)) return rc;
        rc = pmshellTerminateProgram(CM_USB_PROGRAM_ID);
        pmshellExit();
        return rc;
    }

    Result StartUsb() {
        Result rc = pmshellInitialize();
        if (R_FAILED(rc)) return rc;
        const NcmProgramLocation loc = { .program_id = CM_USB_PROGRAM_ID, .storageID = NcmStorageId_None };
        u64 pid = 0;
        rc = pmshellLaunchProgram(0, &loc, &pid);
        pmshellExit();
        return rc;
    }

    // FAT12/16/32, exFAT, NTFS, EXT2/3/4 from the libusbhsfs GPL build.
    bool SupportedUsbFileSystem(u8 type) { return type >= 1 && type <= 8; }

    /* ------------------------------------------------------------------ */
    /* Settings                                                            */
    /* ------------------------------------------------------------------ */

    constexpr const char *ConfigDir     = "sdmc:/config/usbcart";
    constexpr const char *AutoMountPath = "sdmc:/config/usbcart/automount.txt";
    constexpr const char *SourcePath = "sdmc:/config/usbcart/source.txt";
    bool g_sd_source = false;
    bool g_source_loaded = false;

    void LoadSource() {
        if (g_source_loaded) return;
        g_source_loaded = true;
        if (FILE *f = fopen(SourcePath, "rb")) { g_sd_source = fgetc(f) == '1'; fclose(f); }
    }
    void SaveSource() {
        mkdir("sdmc:/config", 0777);
        mkdir(ConfigDir, 0777);
        if (FILE *f = fopen(SourcePath, "wb")) { fputc(g_sd_source ? '1' : '0', f); fclose(f); }
    }

    std::string ReadAutoMount() {
        FILE *f = fopen(AutoMountPath, "rb");
        if (!f) return "";
        char buf[0x300] = {};
        const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        std::string p(buf, n);
        const size_t nl = p.find_first_of("\r\n");
        if (nl != std::string::npos) p.resize(nl);
        return p;
    }

    void WriteAutoMount(const std::string &path) {
        if (path.empty()) { remove(AutoMountPath); return; }
        mkdir("sdmc:/config", 0777);
        mkdir(ConfigDir, 0777);
        if (FILE *f = fopen(AutoMountPath, "wb")) {
            fwrite(path.data(), 1, path.size(), f);
            fclose(f);
        }
    }

    /* ------------------------------------------------------------------ */
    /* Game list: base-game .nsp files on supported USB drives                     */
    /* ------------------------------------------------------------------ */

    struct Game {
        std::string path;
        std::string name;
        u64 size;
    };

    std::vector<Game> g_games;
    bool g_scanned = false;
    bool g_has_usb = false;
    bool g_has_unsupported_fs = false;
    bool g_sd_available = false;
    std::string g_folder;   /* overlay's current folder, relative to the drive root ("" = top) */
    std::string g_focus_target;  /* after going up, the child folder to re-focus ("" = none) */
    bool g_focus_first = false;  /* after entering a folder, focus its first entry */

    std::string ImageType(const char *name) {
        UsbCartImageName parsed;
        if (!usbcartImageName(name, &parsed)) return "";
        std::string type = parsed.extension + 1;
        for (auto &c : type) c = (char)std::toupper((unsigned char)c);
        return type;
    }

    bool IsSupportedImage(const char *name) {
        return !ImageType(name).empty();
    }

    /* Match all parts before showing a single entry; never list part 1+ as games. */
    Thread g_scan_thread{};
    bool g_scan_open = false, g_scan_force = false;
    bool g_scan_failed = false;
    Result g_scan_error = 0;

    bool SplitSize(const std::vector<CmDirEntry> &entries, const UsbCartImageName &name, u64 &size) {
        bool seen[USBCART_MAX_IMAGE_PARTS] = {};
        u64 sizes[USBCART_MAX_IMAGE_PARTS] = {};
        unsigned highest = 0;
        for (const auto &entry : entries) {
            unsigned index;
            if (!name.prefix[0]) {
                if (!usbcartNumber(entry.name, &index)) continue;
            } else {
                UsbCartImageName candidate;
                if (!usbcartImageName(entry.name, &candidate) || !candidate.split ||
                    !usbcartAsciiEqual(candidate.image_name, name.image_name) || !usbcartAsciiEqual(candidate.prefix, name.prefix)) continue;
                index = candidate.index;
            }
            char expected[256];
            if (!usbcartPartName(&name, index, expected, sizeof(expected)) || !usbcartAsciiEqual(entry.name, expected) ||
                seen[index] || entry.is_dir || !entry.size) return false;
            seen[index] = true; sizes[index] = entry.size;
            highest = std::max(highest, index);
        }
        size = 0;
        for (unsigned i = 0; i <= highest; i++) {
            if (!seen[i] || sizes[i] > (u64)INT64_MAX - size) return false;
            size += sizes[i];
        }
        return true;
    }

    void ScanDir(const std::string &dir, int depth, std::vector<Game> &out) {
        if (g_scan_cancel.load() || depth > 8 || out.size() >= 1000) return;
        std::vector<CmDirEntry> entries;
        if (R_FAILED(UsbReadDirectory(dir, entries))) return;
        for (const auto &e : entries) {
            if (g_scan_cancel.load() || out.size() >= 1000) break;
            if (e.name[0] == '.') continue;
            UsbCartImageName name;
            const bool image = usbcartImageName(e.name, &name);
            if (e.is_dir && !image) {
                if (strcasecmp(e.name, "cartmount_cache") == 0 || strcasecmp(e.name, "System Volume Information") == 0 ||
                    strcasecmp(e.name, "$RECYCLE.BIN") == 0) continue;
                ScanDir(JoinPath(dir, e.name), depth + 1, out);
                continue;
            }
            if (!image || (name.split && name.index)) continue;
            u64 tid = 0;
            if (TitleIdFromName(e.name, &tid) && (tid & 0xFFF) != 0) continue; /* update (..800) or DLC */
            if (std::strstr(e.name, "[UPD]") || std::strstr(e.name, "[DLC]")) continue;
            u64 size = e.size;
            if (e.is_dir) {
                if (name.split) continue;
                std::vector<CmDirEntry> parts;
                if (R_FAILED(UsbReadDirectory(JoinPath(dir, e.name), parts))) continue;
                name.split = 1; name.prefix[0] = 0; name.width = 1;
                for (const auto &part : parts) if (!strcmp(part.name, "00")) name.width = 2;
                if (!SplitSize(parts, name, size)) continue;
            } else if (name.split && !SplitSize(entries, name, size)) continue;
            out.push_back(Game{ JoinPath(dir, e.name), DisplayName(e.name), size });
        }
    }

    /* Path relative to its drive root: "ums0:/RPG/game.nsp" -> "RPG/game.nsp". */
    std::string RelToDrive(const std::string &path) {
        if (path.compare(0, 12, "sdmc:/games/") == 0) return path.substr(12);
        const size_t slash = path.find('/');
        return slash == std::string::npos ? path : path.substr(slash + 1);
    }
    /* Directory part of a drive-relative path: "RPG/game.nsp" -> "RPG/", "game.nsp" -> "". */
    std::string DirPrefix(const std::string &rel) {
        const size_t slash = rel.rfind('/');
        return slash == std::string::npos ? std::string() : rel.substr(0, slash + 1);
    }

    /* One entry per game: key = title id from the file name when it has one, else the display
       name. Duplicates keep the best format: XCI, then NSP, then XCZ, then NSZ. */
    int FormatRank(const std::string &path) {
        const std::string t = ImageType(path.c_str());
        return t == "XCI" ? 0 : t == "NSP" ? 1 : t == "XCZ" ? 2 : 3;
    }
    std::string GameKey(const Game &g) {
        u64 tid = 0;
        if (TitleIdFromName(BaseName(g.path).c_str(), &tid)) {
            char key[24];
            std::snprintf(key, sizeof(key), "#%016llx", (unsigned long long)(tid & ~0xFFFull));
            return key;
        }
        std::string k = g.name;
        for (auto &c : k) c = (char)std::tolower((unsigned char)c);
        return k;
    }
    void Deduplicate(std::vector<Game> &games) {
        std::vector<Game> out;
        std::vector<std::string> keys;
        for (const auto &g : games) {
            const std::string k = DirPrefix(RelToDrive(g.path)) + "\n" + GameKey(g);
            size_t i = 0;
            while (i < keys.size() && keys[i] != k) i++;
            if (i == keys.size()) { keys.push_back(k); out.push_back(g); }
            else if (FormatRank(g.path) < FormatRank(out[i].path)) out[i] = g;
        }
        games.swap(out);
    }

    /* The list is cached on the SD card. cm_usb deletes the cache at boot and whenever a USB drive
       is connected or removed, so the drives are only scanned the first time after a reboot, after a
       drive change, or with "Rescan USB drives". */
    const char *GamesCachePath() { return usbcart_cache::Path(g_sd_source); }
    constexpr const char *GamesCacheMagic = usbcart_cache::Magic;

    bool LoadGamesCache() {
        std::vector<usbcart_cache::Entry> entries;
        bool mounted = false, unsupported = false;
        if (!usbcart_cache::Load(g_sd_source, entries, mounted, unsupported)) return false;
        std::vector<Game> games;
        for (const auto &entry : entries) games.push_back(Game{ entry.path, DisplayName(BaseName(entry.path).c_str()), entry.size });
        g_games.swap(games);
        Deduplicate(g_games);
        std::sort(g_games.begin(), g_games.end(), [](const Game &a, const Game &b) { return strcasecmp(a.name.c_str(), b.name.c_str()) < 0; });
        g_has_usb = mounted;
        g_has_unsupported_fs = unsupported;
        g_sd_available = g_sd_source;
        return true;
    }

    void SaveGamesCache() {
        mkdir("sdmc:/config", 0777);
        mkdir("sdmc:/config/usbcart", 0777);
        FILE *f = std::fopen(GamesCachePath(), "w");
        if (!f) return;
        std::fprintf(f, "%s mounted=%d unsupported=%d\n", GamesCacheMagic, g_has_usb ? 1 : 0, g_has_unsupported_fs ? 1 : 0);
        for (const auto &g : g_games) std::fprintf(f, "%llu\t%s\n", (unsigned long long)g.size, g.path.c_str());
        std::fclose(f);
    }

    void ScanGames(bool force = false) {
        if (!force && LoadGamesCache()) { g_scanned = true; return; }
        g_games.clear();
        g_has_usb = g_has_unsupported_fs = false;
        g_sd_available = false;
        std::vector<CmUsbDevice> devices;
        bool listed = false;
        if (g_sd_source) {
            std::vector<CmDirEntry> entries;
            g_sd_available = R_SUCCEEDED(UsbReadDirectory("sdmc:/games", entries));
            if (g_sd_available) ScanDir("sdmc:/games", 0, g_games);
        } else {
            listed = R_SUCCEEDED(UsbListDevices(devices));
        }
        if (!g_sd_source && listed) {
            for (const auto &d : devices) {
                if (!SupportedUsbFileSystem(d.fs_type)) { g_has_unsupported_fs = true; continue; }
                g_has_usb = true;
                ScanDir(std::string(d.name) + "/", 0, g_games);
            }
        }
        if (g_scan_cancel.load()) { g_games.clear(); return; }
        Deduplicate(g_games);
        std::sort(g_games.begin(), g_games.end(), [](const Game &a, const Game &b) { return strcasecmp(a.name.c_str(), b.name.c_str()) < 0; });
        g_scanned = true;
        if (g_sd_available || (listed && !devices.empty())) SaveGamesCache();
    }

    void ScanWorker(void *) {
        TipcService sm{};
        Handle handle = INVALID_HANDLE;
        Result rc = svcConnectToNamedPort(&handle, "sm:");
        if (R_SUCCEEDED(rc)) {
            tipcCreate(&sm, handle);
            rc = tipcDispatch(&sm, 0, .in_send_pid = true);
        }
        if (R_SUCCEEDED(rc)) {
            g_scan_sm = &sm;
            // Always hand the request to cm_usb, even if B already closed the
            // overlay. Shutdown only stops this local status waiter, not the job.
            rc = UsbStartGameScan(g_sd_source, g_scan_force);
            while (R_SUCCEEDED(rc) && !g_scan_cancel.load()) {
                UsbCartGameScanStatus status{};
                rc = UsbGetGameScan(&status);
                if (R_FAILED(rc)) break;
                if (status.version != 1 || status.sd_source != (g_sd_source ? 1u : 0u)) { rc = NotRunning; break; }
                if (status.state == UsbCartScan_Failed) { rc = status.result ? status.result : NotRunning; break; }
                if (status.state == UsbCartScan_Complete) {
                    if (LoadGamesCache()) g_scanned = true;
                    else rc = NotRunning;
                    break;
                }
                svcSleepThread(250000000);
            }
            g_scan_sm = nullptr;
        }
        if (handle != INVALID_HANDLE) svcCloseHandle(handle);
        g_scan_failed = R_FAILED(rc);
        g_scan_error = rc;
        g_scan_done.store(true, std::memory_order_release);
    }
    Result StartScan(bool force) {
        g_scan_cancel.store(false); g_scan_done.store(false);
        g_scan_force = force; g_scan_failed = false; g_scan_error = 0;
        Result rc = threadCreate(&g_scan_thread, ScanWorker, nullptr, nullptr, 0x20000, 0x3b, -2);
        if (R_FAILED(rc)) return rc;
        g_scan_open = true;
        rc = threadStart(&g_scan_thread);
        if (R_FAILED(rc)) { threadClose(&g_scan_thread); g_scan_open = false; }
        return rc;
    }
    void FinishScan() {
        if (!g_scan_open) return;
        threadWaitForExit(&g_scan_thread);
        threadClose(&g_scan_thread);
        g_scan_open = false;
    }

    std::string g_message;   /* result of the last action, if the sysmodule has none */

    std::string StatusLine(bool ok, const UsbCartCardStatus &st) {
        if (!ok) return "cm_usb not running";
        return st.inserted ? "Inserted" : "No card";
    }

    /* ------------------------------------------------------------------ */
    /* GUI                                                                 */
    /* ------------------------------------------------------------------ */

    /* One row of the details page: small grey label on top, value word-wrapped below (up to max_lines).
       It is a focusable list item so the page scrolls with the D-pad / stick like any list. */
    class DetailItem : public tsl::elm::ListItem {
    public:
        DetailItem(const std::string &label, size_t max_lines) : tsl::elm::ListItem(label, ""), m_label(label), m_max(max_lines) {
            m_listItemHeight = 34 + 25 * max_lines + 10;
            m_flags.m_useClickAnimation = false;
        }

        void setText(const std::string &text) {
            if (text == m_textv) return;
            m_textv = text;
            m_lines.clear();
        }

        virtual void draw(tsl::gfx::Renderer *r) override {
            if (m_lines.empty()) m_lines = WrapText(r, m_textv, 20, this->getWidth() - 38, m_max);
            const s32 x = this->getX() + 19;
            s32 y = this->getY() + 24;
            r->drawString(m_label, false, x, y, 16, a(tsl::sectionTextColor));
            y += 27;
            const tsl::Color c = m_focused ? tsl::selectedTextColor : tsl::defaultTextColor;
            for (const auto &l : m_lines) {
                r->drawString(l, false, x, y, 20, a(c));
                y += 25;
            }
        }

        virtual void layout(u16, u16, u16, u16) override {
            this->setBoundaries(this->getX() + 3, this->getY(), this->getWidth() + 9, m_listItemHeight);
            m_lines.clear();
        }

    private:
        std::string m_label, m_textv;
        size_t m_max;
        std::vector<std::string> m_lines;
    };


    /* sd:/config/usbcart/fs_status.txt is written by cm_usb from the FS payload's "ucart:fs" report.
       Show its first line plus the step that was reached, e.g. "running - answered cm_usb". */
    std::string ReadFsStatus() {
        FILE *f = fopen("sdmc:/config/usbcart/fs_status.txt", "rb");
        if (!f) return "No status yet (cm_usb writes it shortly after boot)";
        char buf[1024] = {};
        const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        std::string text(buf, n);
        std::string first = text.substr(0, text.find('\n'));
        if (first.rfind("FS payload: ", 0) == 0) first = first.substr(12);
        /* Last ticked step: the latest "[x] ..." line. */
        std::string reached;
        for (size_t at = text.find("[x] "); at != std::string::npos; at = text.find("[x] ", at + 4)) {
            reached = text.substr(at + 4, text.find('\n', at) - at - 4);
        }
        return reached.empty() ? first : first + " - " + reached;
    }

    bool BootStatusStartsWith(const char *value) {
        FILE *f = fopen(USBCART_BOOT_STATUS_PATH, "rb");
        if (!f) return false;
        char prefix[13] = {};
        fread(prefix, 1, 12, f); fclose(f);
        return !strncmp(prefix, value, strlen(value));
    }
    bool UnsupportedFsFirmware() { return BootStatusStartsWith("UNSUPPORTED:"); }
    bool BootDisabled() { return BootStatusStartsWith("DISABLED:"); }

    class InfoGui : public tsl::Gui {
        enum Row { R_Status, R_Message, R_Game, R_File, R_TitleId, R_Image, R_Contents, R_Error, R_Hook, R_Auto, R_Count };
        DetailItem *m_rows[R_Count] = {};
        u64 m_last_refresh = 0;

        void Refresh() {
            std::string v[R_Count];
            for (auto &x : v) x = "-";
            char buf[64];
            UsbCartCardStatus st{};
            const bool ok = R_SUCCEEDED(UsbCartGetStatus(&st));
            v[R_Status]  = StatusLine(ok, st);
            v[R_Message] = ok && st.message[0] ? std::string(st.message) : (g_message.empty() ? std::string("None") : g_message);
            if (ok && st.inserted) {
                v[R_Game] = DisplayName(BaseName(st.path).c_str());
                v[R_File] = st.path;
                if (st.application_id) { std::snprintf(buf, sizeof(buf), "%016lX", st.application_id); v[R_TitleId] = buf; }
                v[R_Image] = ImageType(st.path) + "  " + FormatSize(st.image_size) + "  (card " + FormatSize(st.virtual_size) + ")";
                std::snprintf(buf, sizeof(buf), "%u NCAs, %u/%u ticket(s) imported", st.nca_count, st.tickets_imported, st.ticket_count);
                v[R_Contents] = buf;
            } else {
                v[R_Game] = "No virtual game card inserted";
            }
            if (ok && st.last_result) {
                std::snprintf(buf, sizeof(buf), "0x%X (%u-%04u)", st.last_result, 2000 + R_MODULE(st.last_result), R_DESCRIPTION(st.last_result));
                v[R_Error] = buf;
            } else {
                v[R_Error] = "None";
            }
            v[R_Hook] = UnsupportedFsFirmware() ? USBCART_UNSUPPORTED_FS_MESSAGE :
                        BootDisabled() ? USBCART_BOOT_DISABLED_MESSAGE : ReadFsStatus();
            const std::string automount = ReadAutoMount();
            v[R_Auto] = automount.empty() ? std::string("Off") : automount;
            for (int i = 0; i < R_Count; i++) m_rows[i]->setText(v[i]);
        }

    public:
        tsl::elm::Element *createUI() override {
            auto *frame = new tsl::elm::OverlayFrame("USB Cart Mounter", "Details");
            auto *list = new tsl::elm::List();
            static const struct { const char *label; size_t lines; } kRows[R_Count] = {
                {"Status", 1}, {"Message", 3}, {"Game", 2}, {"File", 4}, {"Title ID", 1},
                {"Image", 1}, {"Contents", 1}, {"Last error", 1}, {"FS hook", 3}, {"Auto-mount at boot", 4},
            };
            for (int i = 0; i < R_Count; i++) {
                m_rows[i] = new DetailItem(kRows[i].label, kRows[i].lines);
                list->addItem(m_rows[i]);
            }
            this->Refresh();
            frame->setContent(list);
            return frame;
        }

        void update() override {
            const u64 now = armTicksToNs(armGetSystemTick());
            if (now - m_last_refresh > 500000000ull) {
                m_last_refresh = now;
                this->Refresh();
            }
        }
    };

    bool g_loading_notice = false;
    void ShowLoadingNotice() {
        if (g_loading_notice) return;
        g_loading_notice = true;
        if (tsl::notification)
            tsl::notification->showNow(g_sd_source ? "MicroSD games loading..." : "USB drive loading...",
                24, "USB Cart Mounter", 0, false, "usbcart-loading");
    }
    void HideLoadingNotice() {
        if (g_loading_notice && tsl::notification && tsl::notification->hasActiveFile("usbcart-loading"))
            tsl::notification->dismissFront();
        g_loading_notice = false;
    }

    class MainGui : public tsl::Gui {
        private:
            tsl::elm::ListItem *m_status = nullptr;
            GameListItem *m_image = nullptr;
            GameListItem *m_message = nullptr;
            std::vector<std::pair<GameListItem *, std::string>> m_items;
            std::vector<std::string> m_item_info;   /* "NSP  11.6 GB" per item */
            std::string m_auto_path;
            u64 m_last_refresh = 0;
            bool m_rebuild_pending = false;   /* rescan + rebuild next frame (never inside a listener) */
            bool m_scan_pending = false;
            u64 m_notice_start = 0;
            bool m_force_scan = false;        /* "Rescan USB drives": ignore the cache */
            u64 m_start_wait = 0;             /* non-zero while waiting for cm_usb after "On" */

            std::string ItemValue(size_t i, bool ok, const UsbCartCardStatus &st) const {
                const std::string &path = m_items[i].second;
                const std::string prefix = path == m_auto_path ? "Auto  " : "";
                if (ok && st.inserted && path == st.path) return prefix + "Inserted";
                return prefix + m_item_info[i];
            }
        public:
            tsl::elm::Element *createUI() override {
                LoadSource();
                auto *frame = new tsl::elm::OverlayFrame("USB Cart Mounter", APP_VERSION);
                auto *list  = new tsl::elm::List();

                list->addItem(new tsl::elm::CategoryHeader("Virtual game card"));
                if (UnsupportedFsFirmware()) {
                    auto *warning = new GameListItem("Unsupported FS firmware / variant", "Requires 23.5.0 exFAT - mounting disabled");
                    warning->setClickListener([](u64 keys) {
                        if (g_scan_open) return false;
                        if (keys & HidNpadButton_A) { tsl::changeTo<InfoGui>(); return true; }
                        return false;
                    });
                    list->addItem(warning);
                }
                m_status  = new tsl::elm::ListItem("Status", "...");
                m_image   = new GameListItem("No virtual game card inserted", "Game");
                m_message = new GameListItem("No messages", "Info  -  A: full details");
                for (tsl::elm::ListItem *it : { m_status, static_cast<tsl::elm::ListItem *>(m_image), static_cast<tsl::elm::ListItem *>(m_message) }) {
                    it->setClickListener([](u64 keys) {
                        if (g_scan_open) return false;
                        if (keys & HidNpadButton_A) { tsl::changeTo<InfoGui>(); return true; }
                        return false;
                    });
                    list->addItem(it);
                }

                auto *eject = new tsl::elm::ListItem("Eject virtual game card");
                eject->setClickListener([this, eject](u64 keys) {
                        if (g_scan_open) return false;
                    if (keys & HidNpadButton_A) {
                        const Result rc = UsbCartEject();
                        eject->setValue(R_SUCCEEDED(rc) ? "Ejected" : "Failed");
                        this->Refresh();
                        return true;
                    }
                    return false;
                });
                list->addItem(eject);

                /* On/off: off stops cm_usb so the drive is free for other apps (DBI, ...). */
                const bool running = UsbRunning();
                auto *power = new tsl::elm::ToggleListItem("Storage service (cm_usb)", running);
                power->setStateChangedListener([this](bool on) {
                    if (g_scan_open) return;
                    if (!on) {
                        UsbCartEject();
                        StopUsb();
                        g_games.clear();
                        g_folder.clear();
                        g_scanned = true;
                        m_rebuild_pending = true;
                    } else {
                        StartUsb();
                        m_start_wait = armTicksToNs(armGetSystemTick());
                    }
                });
                list->addItem(power);

                auto *source = new tsl::elm::ListItem("Game source", g_sd_source ? "MicroSD (sd:/games)" : "USB hard drive");
                source->setClickListener([this](u64 keys) {
                    if (!(keys & HidNpadButton_A)) return false;
                    /* VEGA: cambiar de fuente cancela una busqueda que no termina (USB sin disco). */
                    if (g_scan_open) { g_scan_cancel.store(true); FinishScan(); HideLoadingNotice(); }
                    g_sd_source = !g_sd_source;
                    SaveSource();
                    g_games.clear(); g_folder.clear(); g_focus_target = "Game source"; g_focus_first = false;
                    g_scanned = false; m_rebuild_pending = true;
                    return true;
                });
                list->addItem(source);

                const bool backgroundLoading = running && BackgroundScanRunning(g_sd_source);
                if (backgroundLoading) g_scanned = false;
                if (!g_scanned && running && !backgroundLoading && LoadGamesCache()) g_scanned = true;
                m_scan_pending = !g_scanned && running;

                m_auto_path = ReadAutoMount();

                /* A folder may have vanished since it was opened (rescan / drive change). */
                if (!g_folder.empty()) {
                    bool any = false;
                    for (const auto &g : g_games)
                        if (RelToDrive(g.path).compare(0, g_folder.size(), g_folder) == 0) { any = true; break; }
                    if (!any) g_folder.clear();
                }

                char header[96];
                if (g_folder.empty())
                    std::snprintf(header, sizeof(header), "Games on %s (%zu)  -  Y: auto-mount at boot", g_sd_source ? "MicroSD" : "USB", g_games.size());
                else
                    std::snprintf(header, sizeof(header), "/%.*s  -  Y: auto-mount at boot", (int)(g_folder.size() - 1), g_folder.c_str());
                list->addItem(new tsl::elm::CategoryHeader(header));

                if (!running) {
                    list->addItem(new tsl::elm::ListItem("Storage service is off"));
                } else if (m_scan_pending) {
                    list->addItem(new tsl::elm::ListItem(g_sd_source ? "MicroSD games loading..." : "USB drive loading..."));
                } else if (g_sd_source && !g_sd_available) {
                    list->addItem(new tsl::elm::ListItem("Cannot read sd:/games - create the games folder"));
                } else if (!g_sd_source && !g_has_usb && g_has_unsupported_fs) {
                    list->addItem(new tsl::elm::ListItem("USB filesystem is not supported by this driver"));
                } else if (!g_sd_source && !g_has_usb) {
                    list->addItem(new tsl::elm::ListItem("No supported USB drive found"));
                } else if (g_games.empty()) {
                    list->addItem(new tsl::elm::ListItem("No NSP/NSZ/XCI/XCZ images found"));
                }

                /* ".." to the parent folder. */
                if (!g_folder.empty()) {
                    auto *up = new tsl::elm::ListItem("..", "Back");
                    up->setClickListener([this](u64 keys) {
                        if (g_scan_open) return false;
                        if (keys & HidNpadButton_A) {
                            const std::string s = g_folder.substr(0, g_folder.size() - 1);
                            const size_t slash = s.rfind('/');
                            g_focus_target = (slash == std::string::npos) ? s : s.substr(slash + 1);
                            g_folder = (slash == std::string::npos) ? std::string() : s.substr(0, slash + 1);
                            m_rebuild_pending = true;
                            return true;
                        }
                        return false;
                    });
                    list->addItem(up);
                }

                /* Immediate subfolders of the current folder, each with how many games it holds. */
                std::string first_content;   /* first subfolder or game inside this folder */
                std::vector<std::string> subs;
                for (const auto &g : g_games) {
                    const std::string rel = RelToDrive(g.path);
                    if (rel.compare(0, g_folder.size(), g_folder) != 0) continue;
                    const std::string rest = rel.substr(g_folder.size());
                    const size_t slash = rest.find('/');
                    if (slash == std::string::npos) continue;
                    const std::string name = rest.substr(0, slash);
                    if (std::find(subs.begin(), subs.end(), name) == subs.end()) subs.push_back(name);
                }
                std::sort(subs.begin(), subs.end(), [](const std::string &a, const std::string &b) { return strcasecmp(a.c_str(), b.c_str()) < 0; });
                for (const auto &name : subs) {
                    const std::string child = g_folder + name + "/";
                    size_t count = 0;
                    for (const auto &g : g_games)
                        if (RelToDrive(g.path).compare(0, child.size(), child) == 0) count++;
                    char val[32];
                    std::snprintf(val, sizeof(val), "Folder  -  %zu", count);
                    if (first_content.empty()) first_content = name;
                    auto *fit = new GameListItem(name, val, true);
                    fit->setClickListener([this, child](u64 keys) {
                        if (g_scan_open) return false;
                        if (keys & HidNpadButton_A) { g_folder = child; g_focus_first = true; m_rebuild_pending = true; return true; }
                        return false;
                    });
                    list->addItem(fit);
                }

                /* Games directly in the current folder. */
                for (const auto &g : g_games) {
                    const std::string rel = RelToDrive(g.path);
                    if (rel.compare(0, g_folder.size(), g_folder) != 0) continue;
                    if (rel.substr(g_folder.size()).find('/') != std::string::npos) continue;
                    if (first_content.empty()) first_content = g.name;
                    const std::string info = ImageType(g.path.c_str()) + "  " + FormatSize(g.size);
                    auto *item = new GameListItem(g.name, info, true);
                    const std::string full = g.path;
                    item->setClickListener([this, full](u64 keys) {
                        if (g_scan_open) return false;
                        if (keys & HidNpadButton_Y) {
                            m_auto_path = (m_auto_path == full) ? std::string() : full;
                            WriteAutoMount(m_auto_path);
                            this->Refresh();
                            return true;
                        }
                        if (keys & HidNpadButton_A) {
                            UsbCartCardStatus st{};
                            const Result rc = UsbCartInsert(full, &st);
                            if (R_FAILED(rc)) {
                                char msg[64];
                                std::snprintf(msg, sizeof(msg), "Insert failed 0x%x", rc);
                                g_message = msg;
                            }
                            this->Refresh();
                            return true;
                        }
                        return false;
                    });
                    list->addItem(item);
                    m_items.emplace_back(item, g.path);
                    m_item_info.push_back(info);
                }

                auto *rescan = new tsl::elm::ListItem(g_sd_source ? "Rescan sd:/games" : "Rescan USB drives");
                rescan->setClickListener([this](u64 keys) {
                        if (g_scan_open) return false;
                    if (keys & HidNpadButton_A) { m_rebuild_pending = true; m_force_scan = true; g_scanned = false; g_folder.clear(); return true; }
                    return false;
                });
                list->addItem(rescan);

                if (!g_focus_target.empty()) { list->jumpToItem(g_focus_target); g_focus_target.clear(); }
                else if (g_focus_first && !first_content.empty()) list->jumpToItem(first_content);
                g_focus_first = false;
                frame->setContent(list);
                if (!m_scan_pending) this->Refresh();
                else { m_status->setValue("Loading games"); m_message->setName(g_sd_source ? "MicroSD games loading..." : "USB drive loading..."); }
                return frame;
            }

            void Refresh() {
                UsbCartCardStatus st{};
                const bool ok = R_SUCCEEDED(UsbCartGetStatus(&st));
                m_status->setValue(UnsupportedFsFirmware() ? "Unsupported FS - mounting disabled" :
                                  BootDisabled() ? "Not enabled for this boot" : StatusLine(ok, st));
                const bool show = ok && st.inserted;
                m_image->setName(show ? DisplayName(BaseName(st.path).c_str()) : std::string("No virtual game card inserted"));
                m_image->setValue(show ? "Game  -  " + ImageType(st.path) + "  " + FormatSize(st.image_size) : std::string("Game"));
                m_message->setName(ok && st.message[0] ? std::string(st.message) : (g_message.empty() ? std::string("No messages") : g_message));
                for (size_t i = 0; i < m_items.size(); ++i) m_items[i].first->setValue(this->ItemValue(i, ok, st));
            }

            /* B goes up one folder first; it only leaves the overlay at the top level. */
            bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState &touchPos,
                             HidAnalogStickState leftJoyStick, HidAnalogStickState rightJoyStick) override {
                (void)keysHeld; (void)touchPos; (void)leftJoyStick; (void)rightJoyStick;
                if (m_scan_pending || m_start_wait != 0) {
                    if (keysDown & HidNpadButton_B) {
                        // Queue the persistent job before returning to Ultrahand.
                        // exitServices joins only the short local IPC waiter.
                        if (!g_scan_open) {
                            Result rc = StartScan(m_force_scan);
                            if (R_FAILED(rc)) { g_scan_failed = true; g_scan_error = rc; }
                        }
                        HideLoadingNotice();
                        return false;
                    }
                    // Keep directional navigation alive while the worker loads.
                    // Action listeners still reject drive operations during a scan.
                    return false;
                }
                if ((keysDown & HidNpadButton_B) && !g_folder.empty()) {
                    const std::string s = g_folder.substr(0, g_folder.size() - 1);
                    const size_t slash = s.rfind('/');
                    g_focus_target = (slash == std::string::npos) ? s : s.substr(slash + 1);
                    g_folder = (slash == std::string::npos) ? std::string() : s.substr(0, slash + 1);
                    m_rebuild_pending = true;
                    return true;
                }
                return false;
            }

            void update() override {
                const u64 now = armTicksToNs(armGetSystemTick());
                if (m_rebuild_pending) {
                    m_rebuild_pending = false;
                    if (!g_scanned && !m_force_scan && LoadGamesCache()) g_scanned = true;
                    if (g_scanned) { tsl::swapTo<MainGui>(); return; }
                    m_scan_pending = true;
                }
                if (m_start_wait != 0) {
                    ShowLoadingNotice();
                    const u64 waited = now - m_start_wait;
                    if ((UsbRunning() && waited > 2500000000ull) || waited > 10000000000ull) {
                        m_start_wait = 0;
                        g_scanned = false;
                        m_scan_pending = true;
                        m_force_scan = true;
                    }
                }
                if (m_scan_pending) {
                    ShowLoadingNotice();
                    if (!m_notice_start) { m_notice_start = now; return; }
                    if (!g_scan_open) {
                        if (now - m_notice_start < 150000000ull) return;
                        Result rc = StartScan(m_force_scan);
                        if (R_FAILED(rc)) {
                            g_scan_failed = true; g_scan_error = rc;
                            g_scan_done.store(true, std::memory_order_release);
                        }
                    }
                    // Never poll card status on the UI thread while the scan owns
                    // a slow directory request on cm:usb's control queue.
                    if (!g_scan_done.load(std::memory_order_acquire)) return;
                    FinishScan();
                    if (g_scan_cancel.load() || g_scan_failed) {
                        g_scanned = true;
                        if (g_scan_cancel.load()) g_message = "Loading cancelled. Select Rescan to try again.";
                        else {
                            char message[96];
                            std::snprintf(message, sizeof(message), "USB query failed (0x%X). Select Rescan to retry.", g_scan_error);
                            g_message = message;
                        }
                    }
                    m_scan_pending = false;
                    HideLoadingNotice();
                    tsl::swapTo<MainGui>();
                    return;
                }
                if (now - m_last_refresh > 1000000000ull) {
                    m_last_refresh = now;
                    this->Refresh();
                }
            }
    };

    class UsbCartOverlay : public tsl::Overlay {
        public:
            void initServices() override {}
            void exitServices() override { g_scan_cancel.store(true); FinishScan(); HideLoadingNotice(); }
            void onShow() override {}
            void onHide() override {}

            std::unique_ptr<tsl::Gui> loadInitialGui() override {
                return initially<MainGui>();
            }
    };

}

int main(int argc, char **argv) {
    return tsl::loop<UsbCartOverlay>(argc, argv);
}
