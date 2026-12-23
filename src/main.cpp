// 种子结构罗盘 (Seed Structure Compass)
// Native preloader mod for Minecraft Bedrock 1.26.6X.
//
// Seed -> structures (vendored cubiomes_bedrock) -> HUD compass/waypoints via
// the launcher's draw-command overlay (same mechanism as BedrockTools' Compass).
// Structures with a known Y are shown with a height delta; the rest are shown as
// bearing-only compass markers with an explicit distance.

#include <pl/Mod.hpp>
#include <pl/Logger.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

#include <EGL/egl.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "scan.h"

namespace seedmap {
namespace {

constexpr const char *kTag = "SeedMap";
constexpr const char *kModuleId = "SeedStructureCompass";
constexpr int kMaxResults = 32768;
constexpr size_t kKeepResults = 512;
constexpr double kPi = 3.14159265358979323846;

void logLine(char level, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    auto &logger = pl::log::Logger::getOrCreate(kTag);
    switch (level) {
        case 'E': logger.error("{}", buf); break;
        case 'W': logger.warn("{}", buf); break;
        case 'D': logger.debug("{}", buf); break;
        default: logger.info("{}", buf); break;
    }
}

std::mutex g_fileLogMu;
std::string g_fileLogPath;
uint64_t nowMs();

void fileLog(const char *fmt, ...) {
    if (g_fileLogPath.empty()) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_fileLogMu);
    std::FILE *f = std::fopen(g_fileLogPath.c_str(), "a");
    if (!f) return;
    std::fprintf(f, "[%llu] %s\n", (unsigned long long)nowMs(), buf);
    std::fclose(f);
}

uint64_t parseSeed(const std::string &text) {
    if (text.empty()) return 0;
    if (text[0] == '-') return static_cast<uint64_t>(std::strtoll(text.c_str(), nullptr, 10));
    return static_cast<uint64_t>(std::strtoull(text.c_str(), nullptr, 10));
}

uint64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------- memory guard
struct MapRange { uintptr_t lo, hi; };

// Android/arm64 pointers may carry a top-byte tag (TBI/MTE). The kernel maps
// never contain that tag, so normalize before any range comparison.
inline uintptr_t untagPtr(uintptr_t p) {
    return p & 0x00FFFFFFFFFFFFFFULL;
}

class Maps {
public:
    bool readable(const void *ptr, size_t len) {
        if (!ptr || len == 0) return false;
        const uintptr_t a = untagPtr(reinterpret_cast<uintptr_t>(ptr));
        const uintptr_t b = a + len;
        if (b < a) return false;
        std::lock_guard<std::mutex> lk(m_mu);
        for (const auto &r : m_ranges) {
            if (a >= r.lo && b <= r.hi) return true;
        }
        return false;
    }

    // Called from the worker thread only.
    void refresh() {
        std::vector<MapRange> next;
        std::ifstream f("/proc/self/maps");
        std::string line;
        while (std::getline(f, line)) {
            unsigned long lo = 0, hi = 0;
            char perms[8] = {};
            if (std::sscanf(line.c_str(), "%lx-%lx %7s", &lo, &hi, perms) != 3) continue;
            if (perms[0] != 'r') continue;
            next.push_back({static_cast<uintptr_t>(lo), static_cast<uintptr_t>(hi)});
        }
        std::lock_guard<std::mutex> lk(m_mu);
        m_ranges.swap(next);
    }

private:
    std::mutex m_mu;
    std::vector<MapRange> m_ranges;
};

Maps g_maps;

template <typename T>
bool safeRead(const void *base, size_t offset, T &out) {
    const uintptr_t p = untagPtr(reinterpret_cast<uintptr_t>(base)) + offset;
    if (!g_maps.readable(reinterpret_cast<const void *>(p), sizeof(T))) return false;
    std::memcpy(&out, reinterpret_cast<const void *>(p), sizeof(T));
    return true;
}

struct Vec3f { float x, y, z; };
struct Vec2f { float x, y; };

// ---------------------------------------------------------------- settings
std::mutex g_cfgMu;
std::string g_cfgPath;

struct Settings {
    std::string seedText = "0";
    uint64_t seed = 0;
    int dim = 0;
    int radius = 2048;
    int maxMarkers = 6;
    bool compass = true;
    bool list = true;
    bool showY = true;
    bool worldPins = false;
    bool minimap = true;
    int mapSize = 380;
    int mapX = -1;
    int mapY = 170;
    int mapScale = 40;   // percent of 1 px per block
    int fov = 70;
    int uiScale = 100;
    int barY = 56;
    int barX = -1;       // -1 = auto centre
    uint32_t mask = 0;
};

Settings g_cfg;

std::atomic<bool> g_enabled{true};
std::atomic<bool> g_menuRegistered{false};

struct UserPoint {
    std::string name;
    int x = 0, y = INT32_MIN, z = 0;
    uint32_t color = 0xFFFFD966;
};
std::mutex g_userMu;
std::vector<UserPoint> g_userPoints;
std::filesystem::path g_modRoot;
std::string g_userDirty;
std::atomic<bool> g_eglHooked{false};
std::atomic<bool> g_clientHooked{false};
std::atomic<bool> g_dirty{true};
std::atomic<uint32_t> g_configEpoch{1};

uint32_t defaultMask() {
    return (1u << SM_VILLAGE) | (1u << SM_DESERT_TEMPLE) | (1u << SM_JUNGLE_TEMPLE) |
           (1u << SM_SWAMP_HUT) | (1u << SM_IGLOO) | (1u << SM_MONUMENT) |
           (1u << SM_MANSION) | (1u << SM_OUTPOST) | (1u << SM_RUINED_PORTAL) |
           (1u << SM_ANCIENT_CITY) | (1u << SM_TREASURE) | (1u << SM_MINESHAFT) |
           (1u << SM_STRONGHOLD) | (1u << SM_SHIPWRECK) | (1u << SM_TRIAL_CHAMBERS) |
           (1u << SM_FORTRESS) | (1u << SM_BASTION) | (1u << SM_END_CITY);
}

void saveConfig() {
    if (g_cfgPath.empty()) return;
    Settings s;
    {
        std::lock_guard<std::mutex> lk(g_cfgMu);
        s = g_cfg;
    }
    const std::string tmp = g_cfgPath + ".tmp";
    std::ofstream f(tmp, std::ios::trunc);
    if (!f) return;
    f << "cfg_ver=2\n";
    f << "seed=" << s.seedText << "\n";
    f << "dim=" << s.dim << "\n";
    f << "radius=" << s.radius << "\n";
    f << "markers=" << s.maxMarkers << "\n";
    f << "compass=" << (s.compass ? 1 : 0) << "\n";
    f << "list=" << (s.list ? 1 : 0) << "\n";
    f << "show_y=" << (s.showY ? 1 : 0) << "\n";
    f << "world_pins=" << (s.worldPins ? 1 : 0) << "\n";
    f << "minimap=" << (s.minimap ? 1 : 0) << "\n";
    f << "map_size=" << s.mapSize << "\n";
    f << "map_x=" << s.mapX << "\n";
    f << "map_y=" << s.mapY << "\n";
    f << "map_scale=" << s.mapScale << "\n";
    f << "fov=" << s.fov << "\n";
    f << "ui_scale=" << s.uiScale << "\n";
    f << "bar_x=" << s.barX << "\n";
    f << "bar_y=" << s.barY << "\n";
    f << "mask=" << s.mask << "\n";
    f.close();
    std::rename(tmp.c_str(), g_cfgPath.c_str());
}

void loadConfig() {
    Settings s;
    s.mask = defaultMask();
    int cfgVer = 0;
    std::ifstream f(g_cfgPath);
    if (f) {
        std::string line;
        while (std::getline(f, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = line.substr(0, eq);
            const std::string v = line.substr(eq + 1);
            if (k == "cfg_ver") cfgVer = std::atoi(v.c_str());
            else if (k == "seed") s.seedText = v;
            else if (k == "dim") s.dim = std::atoi(v.c_str());
            else if (k == "radius") s.radius = std::atoi(v.c_str());
            else if (k == "markers") s.maxMarkers = std::atoi(v.c_str());
            else if (k == "compass") s.compass = (v == "1");
            else if (k == "list") s.list = (v == "1");
            else if (k == "show_y") s.showY = (v == "1");
            else if (k == "world_pins") s.worldPins = (v == "1");
            else if (k == "minimap") s.minimap = (v == "1");
            else if (k == "map_size") s.mapSize = std::atoi(v.c_str());
            else if (k == "map_x") s.mapX = std::atoi(v.c_str());
            else if (k == "map_y") s.mapY = std::atoi(v.c_str());
            else if (k == "map_scale") s.mapScale = std::atoi(v.c_str());
            else if (k == "fov") s.fov = std::atoi(v.c_str());
            else if (k == "ui_scale") s.uiScale = std::atoi(v.c_str());
            else if (k == "bar_x") s.barX = std::atoi(v.c_str());
            else if (k == "bar_y") s.barY = std::atoi(v.c_str());
            else if (k == "mask") s.mask = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
        }
    }
    s.dim = std::clamp(s.dim, 0, 2);
    s.radius = std::clamp(s.radius, 256, 8192);
    s.maxMarkers = std::clamp(s.maxMarkers, 1, 10);
    s.uiScale = std::clamp(s.uiScale, 50, 300);
    s.fov = std::clamp(s.fov, 30, 110);
    s.mapSize = std::clamp(s.mapSize, 160, 620);
    s.mapX = std::clamp(s.mapX, -1, 4000);
    s.mapY = std::clamp(s.mapY, 0, 2000);
    s.mapScale = std::clamp(s.mapScale, 5, 200);
    s.barY = std::clamp(s.barY, 0, 2000);
    s.barX = std::clamp(s.barX, -1, 4000);
    if (cfgVer < 2) {
        // 1.0.x shipped with experimental 3D pins on; the LeviMap-style panel
        // is the default now, and pins stay opt-in.
        s.worldPins = false;
        s.minimap = true;
    }
    s.seed = parseSeed(s.seedText);
    if (s.mask == 0) s.mask = defaultMask();
    std::lock_guard<std::mutex> lk(g_cfgMu);
    g_cfg = s;
}

std::filesystem::path waypointFile(int dim) {
    return g_modRoot / "waypoints" / ("dim_" + std::to_string(dim) + "_waypoints.json");
}

void loadUserWaypoints() {
    int dim = 0;
    {
        std::lock_guard<std::mutex> lk(g_cfgMu);
        dim = g_cfg.dim;
    }
    std::vector<UserPoint> out;
    std::ifstream f(waypointFile(dim));
    if (f) {
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        auto j = nlohmann::json::parse(text, nullptr, false);
        if (!j.is_discarded()) {
            const nlohmann::json *arr = nullptr;
            if (j.is_array()) arr = &j;
            else if (j.is_object() && j.contains("waypoints") && j["waypoints"].is_array())
                arr = &j["waypoints"];
            if (arr) {
                for (const auto &e : *arr) {
                    if (!e.is_object()) continue;
                    UserPoint p;
                    p.name = e.value("name", std::string("路径点"));
                    p.x = e.value("x", 0);
                    p.z = e.value("z", 0);
                    if (e.contains("y") && e["y"].is_number()) p.y = e["y"].get<int>();
                    if (e.contains("color") && e["color"].is_number()) {
                        p.color = static_cast<uint32_t>(e["color"].get<std::int64_t>());
                    }
                    if (p.name.empty()) p.name = "路径点";
                    out.push_back(std::move(p));
                }
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_userMu);
        g_userPoints.swap(out);
    }
}

void saveUserWaypoints() {
    int dim = 0;
    std::vector<UserPoint> pts;
    {
        std::lock_guard<std::mutex> lk(g_cfgMu);
        dim = g_cfg.dim;
    }
    {
        std::lock_guard<std::mutex> lk(g_userMu);
        pts = g_userPoints;
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &p : pts) {
        nlohmann::json e;
        e["name"] = p.name;
        e["x"] = p.x;
        e["z"] = p.z;
        if (p.y != INT32_MIN) e["y"] = p.y;
        e["color"] = static_cast<std::uint32_t>(p.color);
        arr.push_back(std::move(e));
    }
    std::error_code ec;
    const auto file = waypointFile(dim);
    std::filesystem::create_directories(file.parent_path(), ec);
    const std::string tmp = file.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) return;
        f << arr.dump(2);
    }
    std::rename(tmp.c_str(), file.string().c_str());
}


// ---------------------------------------------------------------- player view
struct PlayerView {
    bool valid = false;
    float x = 0, y = 0, z = 0;
    float yaw = 0, pitch = 0;
};

std::mutex g_pvMu;
PlayerView g_pv;

using GetLocalPlayerFn = void *(*)(void *);
using ClientUpdateFn = void *(*)(void *, bool);
using SwapFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
using NormalTickFn = void *(*)(void *);
using GetFovFn = float (*)(void *, float, int);

GetLocalPlayerFn g_getLocalPlayer = nullptr;
ClientUpdateFn g_origClientUpdate = nullptr;
NormalTickFn g_origNormalTick = nullptr;
GetFovFn g_origGetFov = nullptr;
SwapFn g_origSwap = nullptr;
std::atomic<void *> g_client{nullptr};
std::atomic<bool> g_clientSeen{false};

struct CamView { bool valid = false; float x = 0, y = 0, z = 0; };
std::mutex g_camMu;
CamView g_cam;
std::atomic<int> g_stage{0};
std::atomic<float> g_gameFov{0};

constexpr size_t kActorStateVector = 0x228;
constexpr size_t kActorRotation = 0x238;

void invalidatePlayer() {
    std::lock_guard<std::mutex> lk(g_pvMu);
    g_pv.valid = false;
}

void applyPlayer(void *player) {
    if (!player) { invalidatePlayer(); return; }
    void *sv = nullptr;
    void *rc = nullptr;
    if (!safeRead(player, kActorStateVector, sv) || !sv) {
        g_stage.store(4);
        static std::atomic<bool> l1{false};
        if (!l1.exchange(true)) fileLog("applyPlayer: sv ptr read failed player=%p raw_sv=%p", player, sv);
        invalidatePlayer();
        return;
    }
    if (!safeRead(player, kActorRotation, rc) || !rc) {
        g_stage.store(5);
        static std::atomic<bool> l2{false};
        if (!l2.exchange(true)) fileLog("applyPlayer: rot ptr read failed player=%p raw_rc=%p", player, rc);
        invalidatePlayer();
        return;
    }
    Vec3f pos{};
    Vec2f rot{};
    if (!safeRead(sv, 0, pos) || !safeRead(rc, 0, rot)) {
        g_stage.store(6);
        static std::atomic<bool> l3{false};
        if (!l3.exchange(true)) fileLog("applyPlayer: vec read failed sv=%p rc=%p", sv, rc);
        invalidatePlayer();
        return;
    }
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) {
        invalidatePlayer();
        return;
    }
    if (!std::isfinite(rot.x) || !std::isfinite(rot.y)) { invalidatePlayer(); return; }
    {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            fileLog("first player sample: pos=%.2f,%.2f,%.2f yaw=%.2f pitch=%.2f",
                    pos.x, pos.y, pos.z, rot.y, rot.x);
        }
    }
    g_stage.store(7);
    std::lock_guard<std::mutex> lk(g_pvMu);
    g_pv = PlayerView{true, pos.x, pos.y, pos.z, rot.y, rot.x};
}

bool inGameImage(const void *ptr) {
    static std::mutex mu;
    static std::vector<MapRange> ranges;
    static uint64_t last = 0;
    const uintptr_t a = untagPtr(reinterpret_cast<uintptr_t>(ptr));
    {
        std::lock_guard<std::mutex> lk(mu);
        const uint64_t now = nowMs();
        if (now - last > 2000 || ranges.empty()) {
            last = now;
            ranges.clear();
            std::ifstream f("/proc/self/maps");
            std::string line;
            while (std::getline(f, line)) {
                if (line.find("libminecraftpe.so") == std::string::npos) continue;
                unsigned long lo = 0, hi = 0;
                char perms[8] = {};
                if (std::sscanf(line.c_str(), "%lx-%lx %7s", &lo, &hi, perms) != 3) continue;
                if (perms[2] != 'x') continue;
                ranges.push_back({static_cast<uintptr_t>(lo), static_cast<uintptr_t>(hi)});
            }
        }
        for (const auto &r : ranges)
            if (a >= r.lo && a < r.hi) return true;
    }
    return false;
}

void *playerFromVTable(void *client) {
    if (!g_maps.readable(client, 8)) return nullptr;
    void **vt = nullptr;
    std::memcpy(&vt, reinterpret_cast<const void *>(untagPtr(reinterpret_cast<uintptr_t>(client))), sizeof(vt));
    if (!vt || !g_maps.readable(vt, 32 * sizeof(void *))) return nullptr;
    void *fn = nullptr;
    std::memcpy(&fn, reinterpret_cast<void *>(untagPtr(reinterpret_cast<uintptr_t>(vt)) + 31 * sizeof(void *)),
                sizeof(fn));
    if (!fn || !inGameImage(fn)) return nullptr;
    using Fn = void *(*)(void *);
    return reinterpret_cast<Fn>(fn)(client);
}

void updatePlayer(void *client) {
    if (!client) { g_stage.store(1); invalidatePlayer(); return; }
    /* the client may have been destroyed with the world: never call through
     * a pointer that is not inside a readable mapping. */
    if (!g_maps.readable(client, 16)) { g_stage.store(1); invalidatePlayer(); return; }
    void *player = playerFromVTable(client);
    if (!player) g_stage.store(2);
    if (!player && g_getLocalPlayer) {
        static std::atomic<bool> loggedFallback{false};
        if (!loggedFallback.exchange(true)) fileLog("vtable[31] null, trying signature (client=%p)", client);
        player = g_getLocalPlayer(client);
    }
    if (!player) {
        g_stage.store(3);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) fileLog("no local player (client=%p)", client);
        invalidatePlayer();
        return;
    }
    {
        static std::atomic<bool> loggedPlayer{false};
        if (!loggedPlayer.exchange(true)) fileLog("local player=%p (client=%p)", player, client);
    }
    applyPlayer(player);
}

void addUserWaypoint() {
    PlayerView pv;
    {
        std::lock_guard<std::mutex> lk(g_pvMu);
        pv = g_pv;
    }
    if (!pv.valid) return;
    UserPoint p;
    p.x = (int)std::floor(pv.x);
    p.y = (int)std::floor(pv.y);
    p.z = (int)std::floor(pv.z);
    {
        std::lock_guard<std::mutex> lk(g_userMu);
        p.name = "路径点 " + std::to_string(g_userPoints.size() + 1);
        p.color = 0xFFFFD966;
        g_userPoints.push_back(p);
    }
    saveUserWaypoints();
    fileLog("added waypoint at %d,%d,%d", p.x, p.y, p.z);
}

// ---------------------------------------------------------------- results
struct Marker {
    int kind = 0;
    int x = 0, y = INT32_MIN, z = 0;
    int abandoned = 0;
    double dist = 0;
    double bearing = 0;
    double dy = 0;
};

std::mutex g_resMu;
std::vector<Marker> g_results;
uint64_t g_resultEpoch = 0;
std::atomic<uint64_t> g_scanSerial{0};
std::atomic<uint64_t> g_doneSerial{0};

// ---------------------------------------------------------------- worker
std::thread g_worker;
std::thread g_watcher;
std::thread g_hudTicker;
std::mutex g_cvMu;
std::condition_variable g_cv;
std::atomic<bool> g_run{false};
std::atomic<bool> g_wake{false};

void wakeWorker() {
    {
        std::lock_guard<std::mutex> lk(g_cvMu);
        g_wake = true;
    }
    g_cv.notify_one();
}

struct ScanRequest {
    uint64_t serial = 0;
    uint64_t seed = 0;
    int dim = 0;
    int radius = 0;
    uint32_t mask = 0;
    int cx = 0, cz = 0;
};

void workerMain() {
    std::vector<SMResult> raw(kMaxResults);
    int lastCx = 0, lastCz = 0;
    int lastRadius = 0;
    uint64_t lastSeed = 0;
    int lastDim = -1;
    uint32_t lastMask = 0;

    g_maps.refresh();
    uint64_t lastRefresh = nowMs();
    while (g_run.load(std::memory_order_acquire)) {
        const uint64_t now = nowMs();
        if (now - lastRefresh > 2000) {
            g_maps.refresh();
            lastRefresh = now;
        }
        ScanRequest req;
        bool have = false;
        {
            std::unique_lock<std::mutex> lk(g_cvMu);
            g_cv.wait_for(lk, std::chrono::milliseconds(250), [] {
                return g_wake.load() || !g_run.load();
            });
            g_wake = false;
        }
        if (!g_run.load()) break;

        PlayerView pv;
        {
            std::lock_guard<std::mutex> lk(g_pvMu);
            pv = g_pv;
        }
        Settings cfg;
        {
            std::lock_guard<std::mutex> lk(g_cfgMu);
            cfg = g_cfg;
        }
        if (!pv.valid) continue;

        const bool moved = std::abs((int)pv.x - lastCx) > std::max(128, lastRadius / 2) ||
                           std::abs((int)pv.z - lastCz) > std::max(128, lastRadius / 2);
        const bool changed = cfg.seed != lastSeed || cfg.dim != lastDim ||
                             cfg.radius != lastRadius || cfg.mask != lastMask;
        if (!changed && !moved && !g_dirty.exchange(false)) continue;

        g_dirty.store(false);
        req.serial = ++g_scanSerial;
        req.seed = cfg.seed;
        req.dim = cfg.dim;
        req.radius = cfg.radius;
        req.mask = cfg.mask;
        req.cx = (int)std::floor(pv.x);
        req.cz = (int)std::floor(pv.z);
        lastCx = req.cx;
        lastCz = req.cz;
        lastRadius = req.radius;
        lastSeed = req.seed;
        lastDim = req.dim;
        lastMask = req.mask;

        const auto t0 = nowMs();
        const int n = sm_scan(req.seed, req.dim, req.cx, req.cz, req.radius, req.mask,
                              raw.data(), (int)raw.size());
        if (n < 0) {
            logLine('W', "scan failed seed=%llu dim=%d r=%d",
                    (unsigned long long)req.seed, req.dim, req.radius);
            g_doneSerial.store(req.serial);
            continue;
        }

        std::vector<Marker> out;
        out.reserve((size_t)n);
        for (int i = 0; i < n; ++i) {
            const SMResult &r = raw[(size_t)i];
            Marker m;
            m.kind = r.kind;
            m.x = r.x;
            m.y = r.y;
            m.z = r.z;
            m.abandoned = r.abandoned;
            m.dist = std::hypot((double)r.x - req.cx, (double)r.z - req.cz);
            out.push_back(m);
        }
        std::sort(out.begin(), out.end(), [](const Marker &a, const Marker &b) {
            return a.dist < b.dist;
        });
        if (out.size() > kKeepResults) out.resize(kKeepResults);
        {
            std::lock_guard<std::mutex> lk(g_resMu);
            g_results.swap(out);
            g_resultEpoch = req.serial;
        }
        g_doneSerial.store(req.serial);
        logLine('I', "scan: seed=%llu dim=%d r=%d n=%d in %llums",
                (unsigned long long)req.seed, req.dim, req.radius, n,
                (unsigned long long)(nowMs() - t0));
    }
}

// ---------------------------------------------------------------- structure table
struct KindInfo { const char *name; uint32_t color; };

// ARGB
const KindInfo kKinds[SM_KIND_COUNT] = {
    {"村庄", 0xFFFFD966},       {"沙漠神殿", 0xFFFFCC80}, {"丛林神庙", 0xFF81C784},
    {"女巫小屋", 0xFFBA68C8},   {"雪屋", 0xFFB3E5FC},     {"海底神殿", 0xFF4FC3F7},
    {"林地府邸", 0xFFB39DDB},   {"掠夺者前哨", 0xFFFF8A65}, {"废弃传送门", 0xFFC792EA},
    {"远古城市", 0xFF64B5F6},   {"埋藏宝藏", 0xFFFFD54F}, {"废弃矿井", 0xFFBCAAA4},
    {"要塞", 0xFF90A4AE},       {"沉船", 0xFF80CBC4},     {"海底废墟", 0xFF4DD0E1},
    {"古迹废墟", 0xFFFFB74D},   {"试炼密室", 0xFFFF7043}, {"废弃营地", 0xFFAED581},
    {"下界要塞", 0xFFEF5350},   {"堡垒遗迹", 0xFFFFCA28}, {"末地城", 0xFFCE93D8},
};

// ---------------------------------------------------------------- HUD
constexpr int kMaxCmds = 4096;
int g_screenW = 0, g_screenH = 0;

void cmdText(std::vector<pl::modmenu::DrawCommand> &v, float x, float y, float size,
             uint32_t color, std::string text) {
    if (v.size() >= kMaxCmds || text.empty()) return;
    pl::modmenu::DrawCommand c{};
    c.type = pl::modmenu::DrawCommandType::Text;
    /* the host draws text with (x,y) as the baseline; lift the caller's
     * top-left coordinate to a baseline so layouts read as intended. */
    c.x = x; c.y = y + size * 0.78f; c.size = size; c.color = color;
    c.text = std::move(text);
    v.push_back(std::move(c));
}

void cmdRect(std::vector<pl::modmenu::DrawCommand> &v, float x, float y, float w, float h,
             uint32_t color) {
    if (v.size() >= kMaxCmds) return;
    pl::modmenu::DrawCommand c{};
    c.type = pl::modmenu::DrawCommandType::RectFilled;
    c.x = x; c.y = y; c.w = w; c.h = h; c.color = color;
    v.push_back(c);
}

void cmdLine(std::vector<pl::modmenu::DrawCommand> &v, float x, float y, float x2, float y2,
             uint32_t color, float width) {
    if (v.size() >= kMaxCmds) return;
    pl::modmenu::DrawCommand c{};
    c.type = pl::modmenu::DrawCommandType::Line;
    c.x = x; c.y = y; c.w = x2 - x; c.h = y2 - y; c.color = color; c.size = width;
    v.push_back(c);
}

void cmdTriangle(std::vector<pl::modmenu::DrawCommand> &v, float x1, float y1, float x2,
                 float y2, float x3, float y3, uint32_t color) {
    if (v.size() >= kMaxCmds) return;
    pl::modmenu::DrawCommand c{};
    c.type = pl::modmenu::DrawCommandType::TriangleFilled;
    c.x = x1; c.y = y1; c.w = x2; c.h = y2; c.x3 = x3; c.y3 = y3; c.color = color;
    v.push_back(c);
}

void cmdCircle(std::vector<pl::modmenu::DrawCommand> &v, float x, float y, float r,
               uint32_t color) {
    if (v.size() >= kMaxCmds) return;
    pl::modmenu::DrawCommand c{};
    c.type = pl::modmenu::DrawCommandType::CircleFilled;
    c.x = x; c.y = y; c.size = r; c.color = color;
    v.push_back(c);
}

void cmdRectStroke(std::vector<pl::modmenu::DrawCommand> &v, float x, float y, float w,
                   float h, uint32_t color, float width) {
    if (v.size() >= kMaxCmds) return;
    pl::modmenu::DrawCommand c{};
    c.type = pl::modmenu::DrawCommandType::Rect;
    c.x = x; c.y = y; c.w = w; c.h = h; c.color = color; c.size = width;
    v.push_back(c);
}

void clampToRect(float cx, float cy, float left, float top, float right, float bottom,
                 float &x, float &y) {
    const float dx = x - cx, dy = y - cy;
    if (dx == 0.0f && dy == 0.0f) { x = cx; y = cy; return; }
    float tx = std::numeric_limits<float>::infinity();
    float ty = std::numeric_limits<float>::infinity();
    if (dx > 0.0f) tx = (right - cx) / dx;
    else if (dx < 0.0f) tx = (left - cx) / dx;
    if (dy > 0.0f) ty = (bottom - cy) / dy;
    else if (dy < 0.0f) ty = (top - cy) / dy;
    float t = std::min(tx, ty);
    if (!std::isfinite(t) || t < 0.0f) t = 0.0f;
    x = cx + dx * t;
    y = cy + dy * t;
}

double norm360(double d) {
    d = std::fmod(d, 360.0);
    if (d < 0) d += 360.0;
    return d;
}
double norm180(double d) {
    d = std::fmod(d + 180.0, 360.0);
    if (d < 0) d += 360.0;
    return d - 180.0;
}
double bearingTo(double dx, double dz) { // north = 0, east = 90
    return norm360(std::atan2(dx, -dz) * 180.0 / kPi);
}

const char *cardinal(double deg) {
    const int d = (int)std::lround(norm360(deg)) % 360;
    switch (d) {
        case 0: return "N";
        case 45: return "NE";
        case 90: return "E";
        case 135: return "SE";
        case 180: return "S";
        case 225: return "SW";
        case 270: return "W";
        case 315: return "NW";
        default: return nullptr;
    }
}

std::string fmtDist(double d) {
    char buf[32];
    if (d >= 1000.0) std::snprintf(buf, sizeof(buf), "%.2fkm", d / 1000.0);
    else std::snprintf(buf, sizeof(buf), "%dm", (int)std::lround(d));
    return buf;
}

float textWidth(const std::string &s, float size) {
    float w = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) == 0x80) continue;
        w += (c >= 0xE0 ? 1.0f : 0.56f) * size;
    }
    return w;
}

std::string fmtCoord(const Marker &m, bool showY) {
    char buf[96];
    if (m.y == INT32_MIN || !showY)
        std::snprintf(buf, sizeof(buf), "X %d  Z %d", m.x, m.z);
    else
        std::snprintf(buf, sizeof(buf), "X %d  Y %d  Z %d", m.x, m.y, m.z);
    return buf;
}

void submitEmpty() {
    pl::modmenu::submitDrawCommands(kModuleId, std::span<const pl::modmenu::DrawCommand>{});
}

std::atomic<uint64_t> g_lastHudMs{0};
std::mutex g_buildMu;
float g_dispYaw = 0;
bool g_dispYawInit = false;
struct PinSmooth { int kind, x, z; float sx, sy; uint64_t last; };
std::vector<PinSmooth> g_pinSmooth;

struct ScreenPoint { float x = 0, y = 0, z = 0; bool ok = false; };

// Player-relative pinhole projection (no engine matrix): enough for HUD pins.
ScreenPoint projectWorld(const PlayerView &pv, const CamView &cam, float wx, float wy, float wz,
                         int fovDeg, int scrW, int scrH) {
    ScreenPoint out;
    if (scrW <= 0 || scrH <= 0) return out;
    const double yaw = pv.yaw * kPi / 180.0;
    const double pitch = pv.pitch * kPi / 180.0;
    const double ox = cam.valid ? cam.x : pv.x;
    const double oy = cam.valid ? cam.y : (pv.y + 1.62);
    const double oz = cam.valid ? cam.z : pv.z;
    const double dx = (double)wx + 0.5 - ox;
    const double dy = (double)wy + 0.5 - oy;
    const double dz = (double)wz + 0.5 - oz;

    const double cy = std::cos(yaw), sy = std::sin(yaw);
    const double cp = std::cos(pitch), sp = std::sin(pitch);
    // Minecraft: yaw 0 = +Z (south), 90 = -X (west), 180 = -Z (north).
    // forward f; right = f x worldUp = (-cos yaw, 0, -sin yaw);
    // up = right x forward.
    const double fx = -sy * cp, fy = -sp, fz = cy * cp;
    const double rx = -cy, ry = 0.0, rz = -sy;
    const double ux = ry * fz - rz * fy;
    const double uy = rz * fx - rx * fz;
    const double uz = rx * fy - ry * fx;

    const double xc = dx * rx + dy * ry + dz * rz;
    const double yc = dx * ux + dy * uy + dz * uz;
    const double zc = dx * fx + dy * fy + dz * fz;
    if (zc <= 0.05) return out;

    const double focal = (scrH * 0.5) / std::tan((fovDeg * kPi / 180.0) * 0.5);
    out.x = (float)(scrW * 0.5 + xc / zc * focal);
    out.y = (float)(scrH * 0.5 - yc / zc * focal);
    out.z = (float)zc;
    out.ok = true;
    return out;
}

void refreshCamera() {
    void *ci = g_client.load(std::memory_order_acquire);
    if (!ci) return;
    void *lr = nullptr;
    if (!safeRead(ci, 0x1B8, lr) || !lr) return;
    void *lrp = nullptr;
    if (!safeRead(lr, 0x430, lrp) || !lrp) return;
    Vec3f a{}, b{};
    const bool oka = safeRead(lrp, 0x614, a);
    const bool okb = safeRead(lrp, 0x620, b);
    PlayerView pv;
    {
        std::lock_guard<std::mutex> lk(g_pvMu);
        pv = g_pv;
    }
    auto plausible = [&](const Vec3f &v) {
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
        if (!pv.valid) return v.y > -200.0f && v.y < 1000.0f;
        const float dx = v.x - pv.x, dy = v.y - pv.y, dz = v.z - pv.z;
        return dx * dx + dy * dy + dz * dz < 64.0f * 64.0f;
    };
    Vec3f c{};
    bool ok = false;
    if (okb && plausible(b)) { c = b; ok = true; }
    else if (oka && plausible(a)) { c = a; ok = true; }
    if (!ok) return;
    std::lock_guard<std::mutex> lk(g_camMu);
    g_cam = CamView{true, c.x, c.y, c.z};
}

void buildStatusPanel() {
    std::string seedText;
    {
        std::lock_guard<std::mutex> lk(g_cfgMu);
        seedText = g_cfg.seedText;
    }
    std::vector<pl::modmenu::DrawCommand> cmds;
    const float x = 60, y = 140, w = 640, h = 118;
    cmdRect(cmds, x, y, w, h, 0xB0000000);
    cmdText(cmds, x + 12, y + 10, 20, 0xFFFFE082, "种子结构罗盘：已加载，等待本地玩家…");
    char line[192];
    std::snprintf(line, sizeof(line), "种子 %s  |  EGL %s  |  玩家钩子 %s  |  客户端 %s",
                  seedText.c_str(), g_eglHooked.load() ? "OK" : "FAIL",
                  g_clientHooked.load() ? "OK" : "WAIT",
                  g_clientSeen.load() ? "已收到" : "无");
    cmdText(cmds, x + 12, y + 42, 15, 0xFFE0E0E0, line);
    char stageLine[96];
    std::snprintf(stageLine, sizeof(stageLine), "阶段 %d（1客户端 2虚表 3玩家 4状态 5旋转 6向量 7成功）",
                  g_stage.load());
    cmdText(cmds, x + 12, y + 70, 14, 0xFFE0E0E0, stageLine);
    cmdText(cmds, x + 12, y + 94, 13, 0xFFB0B0B0,
            "进入世界后自动显示指南针；日志见 mod 目录 seedmap.log");
    pl::modmenu::submitDrawCommands(kModuleId,
        std::span<const pl::modmenu::DrawCommand>(cmds.data(), cmds.size()));
}

void buildHud() {
    std::lock_guard<std::mutex> buildLock(g_buildMu);
    const uint64_t now = nowMs();
    {
        static std::atomic<uint64_t> lastDiag{0};
        uint64_t prev = lastDiag.load(std::memory_order_relaxed);
        if (now - prev > 5000 && lastDiag.compare_exchange_strong(prev, now)) {
            fileLog("hud tick: egl=%d clientHook=%d clientSeen=%d screen=%dx%d",
                    g_eglHooked.load() ? 1 : 0, g_clientHooked.load() ? 1 : 0,
                    g_clientSeen.load() ? 1 : 0, g_screenW, g_screenH);
        }
    }
    uint64_t last = g_lastHudMs.load(std::memory_order_relaxed);
    if (now - last < 15) return;
    g_lastHudMs.store(now, std::memory_order_relaxed);
    refreshCamera();
    if (!g_enabled.load(std::memory_order_relaxed)) {
        submitEmpty();
        return;
    }
    PlayerView pv;
    {
        std::lock_guard<std::mutex> lk(g_pvMu);
        pv = g_pv;
    }
    if (!pv.valid) {
        buildStatusPanel();
        return;
    }

    Settings cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfgMu);
        cfg = g_cfg;
    }
    std::vector<Marker> res;
    {
        std::lock_guard<std::mutex> lk(g_resMu);
        res = g_results;
    }

    CamView cam;
    {
        std::lock_guard<std::mutex> lk(g_camMu);
        cam = g_cam;
    }
    if (!g_dispYawInit) {
        g_dispYaw = pv.yaw;
        g_dispYawInit = true;
    } else {
        const double delta = norm180(pv.yaw - g_dispYaw);
        const double alpha = 1.0 - std::exp(-30.0 * 0.016);
        g_dispYaw = (float)(g_dispYaw + delta * alpha);
    }
    PlayerView view = pv;
    view.yaw = g_dispYaw;

    const float sc = cfg.uiScale / 100.0f;
    const float barH = 64.0f * sc;
    float barW = 880.0f * sc;
    if (g_screenW > 0) barW = std::min(barW, (float)g_screenW * 0.90f);
    const float barX = (cfg.barX < 0)
                           ? (g_screenW > 0 ? ((float)g_screenW - barW) * 0.5f : 60.0f)
                           : (float)cfg.barX;
    const float barY = (float)cfg.barY;
    const float cx = barX + barW * 0.5f;
    const float cy = barY + barH * 0.5f;

    const double playerBearing = norm360((double)view.yaw + 180.0);
    const double range = 90.0;
    const double pxPerDeg = (barW * 0.5) / range;

    std::vector<pl::modmenu::DrawCommand> cmds;
    cmds.reserve(320);

    int knownY = 0;
    for (const auto &m : res)
        if (m.y != INT32_MIN) ++knownY;

    // panel
    cmdRect(cmds, barX - 14 * sc, barY - 30 * sc, barW + 28 * sc, barH + 208 * sc, 0xAA000000);

    char title[192];
    std::snprintf(title, sizeof(title), "种子 %s  ·  %s  ·  %zu 个结构（精确 Y %d）",
                  cfg.seedText.c_str(),
                  cfg.dim == 0 ? "主世界" : cfg.dim == 1 ? "下界" : "末地",
                  res.size(), knownY);
    cmdText(cmds, barX, barY - 28 * sc, 20 * sc, 0xFFE0E0E0, title);

    if (cfg.compass) {
        // compass strip
        cmdRect(cmds, barX, barY, barW, barH, 0x66000000);
        cmdLine(cmds, barX, cy, barX + barW, cy, 0x55FFFFFF, 1.0f * sc);

        const double degStep = 15.0;
        const double left = playerBearing - range;
        const double first = std::ceil(left / degStep) * degStep;
        for (double tick = first; tick <= playerBearing + range + degStep; tick += degStep) {
            const float tx = cx + (float)((tick - playerBearing) * pxPerDeg);
            if (tx < barX || tx > barX + barW) continue;
            const double deg = norm360(tick);
            const int d = (int)std::llround(deg) % 360;
            const bool major = (d % 90) == 0;
            const bool mid = (d % 45) == 0;
            const float th = barH * (major ? 0.52f : mid ? 0.38f : 0.24f);
            const uint32_t col = major ? 0xFFF5F5F5 : 0x99FFFFFF;
            cmdLine(cmds, tx, cy - th * 0.5f, tx, cy + th * 0.5f, col, (major ? 2.0f : 1.0f) * sc);
            if (major || mid) {
                char lb[8];
                std::snprintf(lb, sizeof(lb), "%d", d);
                cmdText(cmds, tx, cy + th * 0.5f + 3 * sc, 13 * sc, 0x99FFFFFF, lb);
            }
            if (major)
                if (const char *card = cardinal(deg))
                    cmdText(cmds, tx, cy - th * 0.5f - 19 * sc, 16 * sc, 0xFFFFE082, card);
        }

        // centre pointer (player facing)
        cmdTriangle(cmds, cx - 6 * sc, barY - 10 * sc, cx + 6 * sc, barY - 10 * sc,
                    cx, barY, 0xFFFF5252);

        // markers
        int labels = 0;
        int drawnCount = 0;
        const int maxLabels = std::min(4, cfg.maxMarkers);
        for (const auto &m : res) {
            const double dx = (double)m.x + 0.5 - pv.x;
            const double dz = (double)m.z + 0.5 - pv.z;
            const double b = bearingTo(dx, dz);
            const double rel = norm180(b - playerBearing);
            const double dist = (m.y == INT32_MIN)
                ? std::hypot(dx, dz)
                : std::sqrt(dx * dx + dz * dz + ((double)m.y - pv.y) * ((double)m.y - pv.y));
            const bool inRange = std::abs(rel) <= range;
            uint32_t col = kKinds[m.kind].color;

            if (inRange) {
                const float tx = cx + (float)(rel * pxPerDeg);
                cmdLine(cmds, tx, barY + 6 * sc, tx, barY + barH - 6 * sc, col, 2.5f * sc);
                if (m.y != INT32_MIN) {
                    // known-Y waypoint: diamond pin
                    cmdTriangle(cmds, tx, barY + 1 * sc, tx + 4 * sc, barY + 6 * sc,
                                tx, barY + 11 * sc, col);
                    cmdTriangle(cmds, tx, barY + 1 * sc, tx - 4 * sc, barY + 6 * sc,
                                tx, barY + 11 * sc, col);
                } else {
                    // bearing-only waypoint: tick + dot
                    cmdTriangle(cmds, tx - 4 * sc, barY + 2 * sc, tx + 4 * sc, barY + 2 * sc,
                                tx, barY + 9 * sc, col);
                }
                if (labels < maxLabels && cfg.list) {
                    const std::string label = std::string(kKinds[m.kind].name) + " " + fmtDist(dist);
                    const float est = (float)label.size() * 17 * sc * 0.58f;
                    float lx = std::min(tx + 3 * sc, barX + barW - est - 8 * sc);
                    lx = std::max(barX + 4 * sc, lx);
                    const float ly = barY + barH + 4 * sc + (labels % 2) * 24 * sc;
                    cmdText(cmds, lx, ly, 17 * sc, col, label);
                    if (m.y != INT32_MIN && cfg.showY) {
                        char yb[24];
                        std::snprintf(yb, sizeof(yb), "Y%d", m.y);
                        cmdText(cmds, lx, ly + 18 * sc, 13 * sc, 0xCCFFFFFF, yb);
                    }
                    ++labels;
                }
            } else {
                const bool right = rel > 0;
                const float ax = right ? barX + barW - 8 * sc : barX + 8 * sc;
                cmdTriangle(cmds, ax, cy - 7 * sc, ax, cy + 7 * sc,
                            ax + (right ? 9 * sc : -9 * sc), cy, col);
                if (labels < maxLabels && cfg.list) {
                    char edge[64];
                    std::snprintf(edge, sizeof(edge), "%s %s", kKinds[m.kind].name,
                                  fmtDist(dist).c_str());
                    cmdText(cmds, right ? ax - 150 * sc : ax + 12 * sc, cy + 10 * sc,
                            12 * sc, col, edge);
                    ++labels;
                }
            }
            if (++drawnCount >= cfg.maxMarkers) break;
        }
    }

    // known-Y structures as projected screen waypoints
    if (cfg.worldPins && g_screenW > 0 && g_screenH > 0) {
        int pins = 0;
        const float margin = 36.0f * sc;
        for (const auto &m : res) {
            if (m.y == INT32_MIN || pins >= 3) continue;
            const float liveFov = g_gameFov.load(std::memory_order_relaxed);
            const int useFov = (liveFov > 1.0f && liveFov < 179.0f) ? (int)std::lround(liveFov) : cfg.fov;
            const ScreenPoint sp = projectWorld(view, cam, (float)m.x, (float)m.y, (float)m.z,
                                                useFov, g_screenW, g_screenH);
            if (!sp.ok) continue;
            const double dist = std::sqrt(((double)m.x - pv.x) * ((double)m.x - pv.x) +
                                          ((double)m.z - pv.z) * ((double)m.z - pv.z));
            const double dy = (double)m.y - pv.y;
            float tx = sp.x, ty = sp.y;
            bool off = false;
            if (tx < margin) { tx = margin; off = true; }
            if (tx > (float)g_screenW - margin) { tx = (float)g_screenW - margin; off = true; }
            if (ty < margin + 80 * sc) { ty = margin + 80 * sc; off = true; }
            if (ty > (float)g_screenH - margin) { ty = (float)g_screenH - margin; off = true; }

            PinSmooth *st = nullptr;
            for (auto &p : g_pinSmooth)
                if (p.kind == m.kind && p.x == m.x && p.z == m.z) { st = &p; break; }
            if (!st) {
                g_pinSmooth.push_back(PinSmooth{m.kind, m.x, m.z, tx, ty, now});
                st = &g_pinSmooth.back();
            } else {
                const float ddx = tx - st->sx, ddy = ty - st->sy;
                if (ddx * ddx + ddy * ddy > 220.0f * 220.0f) {
                    st->sx = tx; st->sy = ty;
                } else {
                    const float alpha = 1.0f - std::exp(-40.0f * 0.016f);
                    st->sx += ddx * alpha;
                    st->sy += ddy * alpha;
                }
            }
            st->last = now;
            const float px = st->sx, py = st->sy;

            const uint32_t col = kKinds[m.kind].color;
            const float s = 10.0f * sc;
            cmdCircle(cmds, px + 2 * sc, py + 3 * sc, s * 1.15f, 0x66000000);
            cmdCircle(cmds, px, py, s, 0xCC000000);
            cmdCircle(cmds, px, py, s * 0.78f, col);
            cmdCircle(cmds, px, py, s * 0.28f, 0xFFFFFFFF);
            cmdTriangle(cmds, px - 5 * sc, py + s * 0.7f, px + 5 * sc, py + s * 0.7f,
                        px, py + s * 1.7f, col);

            char label[128];
            std::snprintf(label, sizeof(label), "%s %s", kKinds[m.kind].name, fmtDist(dist).c_str());
            char sub[96];
            std::snprintf(sub, sizeof(sub), "Y %d (%+.0f)  X %d Z %d%s", m.y, dy, m.x, m.z,
                          off ? "  [视野外]" : "");
            const float lx = px + s + 8 * sc;
            const float ly = py - 18 * sc;
            const float lw = std::max(textWidth(label, 15 * sc), textWidth(sub, 12 * sc)) + 12 * sc;
            cmdRect(cmds, lx - 5 * sc, ly - 2 * sc, lw, 40 * sc, 0x88000000);
            cmdText(cmds, lx, ly, 15 * sc, col, label);
            cmdText(cmds, lx, ly + 18 * sc, 12 * sc, 0xCCFFFFFF, sub);
            ++pins;
        }
    }

    // ---- LeviMap-style waypoint panel: exact XZ -> panel projection + edge clamp
    if (cfg.minimap && g_screenW > 0 && g_screenH > 0) {
        const float size = std::min(cfg.mapSize * sc, g_screenW * 0.7f);
        const float mx = (cfg.mapX < 0) ? ((float)g_screenW - size - 18 * sc)
                                        : (float)cfg.mapX;
        const float my = (float)cfg.mapY;
        if (mx > -size && my < g_screenH) {
            cmdRect(cmds, mx, my, size, size, 0xC0101418);
            cmdRectStroke(cmds, mx, my, size, size, 0x665A6A7A, 1.5f * sc);
            char mapTitle[64];
            std::snprintf(mapTitle, sizeof(mapTitle), "路径点  %.2f 格/像素",
                          cfg.mapScale > 0 ? 100.0 / cfg.mapScale : 0.0);
            cmdText(cmds, mx + 10 * sc, my + 7 * sc, 14 * sc, 0xFFE0E0E0, mapTitle);
            cmdText(cmds, mx + size - 46 * sc, my + 7 * sc, 13 * sc, 0xFF7FD1FF, "N");

            const float pad = 14 * sc;
            const float areaX = mx + pad, areaY = my + 30 * sc;
            const float areaW = size - pad * 2, areaH = size - 36 * sc - pad;
            const float ccx = areaX + areaW * 0.5f;
            const float ccy = areaY + areaH * 0.5f;
            const double scale = cfg.mapScale / 100.0; // pixels per block
            const double wx0 = cam.valid ? cam.x : pv.x;
            const double wz0 = cam.valid ? cam.z : pv.z;
            std::vector<UserPoint> ups;
            {
                std::lock_guard<std::mutex> lk(g_userMu);
                ups = g_userPoints;
            }

            // grid (64 blocks)
            const double gridBlocks = (64.0 * scale * sc) < 18.0 ? 128.0 : 64.0;
            const double step = gridBlocks * scale * sc;
            for (double gx = ccx - std::floor((areaW * 0.5) / step) * step; gx <= areaX + areaW; gx += step)
                if (gx >= areaX) cmdLine(cmds, (float)gx, areaY, (float)gx, areaY + areaH, 0x224C6070, 1);
            for (double gy = ccy - std::floor((areaH * 0.5) / step) * step; gy <= areaY + areaH; gy += step)
                if (gy >= areaY) cmdLine(cmds, areaX, (float)gy, areaX + areaW, (float)gy, 0x224C6070, 1);

            // player arrow (north-up): forward = (-sin yaw, cos yaw)
            const double yawRad = (double)view.yaw * kPi / 180.0;
            const float dirX = (float)(-std::sin(yawRad)), dirY = (float)std::cos(yawRad);
            const float perpX = -dirY, perpY = dirX;
            const float ar = 13 * sc;
            cmdTriangle(cmds, ccx + dirX * ar, ccy + dirY * ar,
                        ccx - dirX * ar * 0.55f + perpX * ar * 0.55f,
                        ccy - dirY * ar * 0.55f + perpY * ar * 0.55f,
                        ccx - dirX * ar * 0.55f - perpX * ar * 0.55f,
                        ccy - dirY * ar * 0.55f - perpY * ar * 0.55f, 0xFFFF5252);
            cmdCircle(cmds, ccx, ccy, 3 * sc, 0xFFFFFFFF);

            int shown = 0;
            int labels = 0;
            for (const auto &m : res) {
                if (shown >= cfg.maxMarkers) break;
                const double dx = (double)m.x + 0.5 - wx0;
                const double dz = (double)m.z + 0.5 - wz0;
                float px = ccx + (float)(dx * scale * sc);
                float py = ccy + (float)(dz * scale * sc);
                const bool inside = px >= areaX && px <= areaX + areaW &&
                                    py >= areaY && py <= areaY + areaH;
                float ox = px, oy = py;
                if (!inside) {
                    clampToRect(ccx, ccy, areaX + 8 * sc, areaY + 8 * sc,
                                areaX + areaW - 8 * sc, areaY + areaH - 8 * sc, px, py);
                }
                const double dist = std::sqrt(((double)m.x + 0.5 - pv.x) * ((double)m.x + 0.5 - pv.x) +
                                              ((double)m.z + 0.5 - pv.z) * ((double)m.z + 0.5 - pv.z));
                const uint32_t col = kKinds[m.kind].color;
                if (!inside) {
                    const float ang = std::atan2(oy - ccy, ox - ccx);
                    const float ax = std::cos(ang), ay = std::sin(ang);
                    cmdTriangle(cmds, px + ax * 9 * sc, py + ay * 9 * sc,
                                px - ay * 5 * sc, py + ax * 5 * sc,
                                px + ay * 5 * sc, py - ax * 5 * sc, col);
                    cmdCircle(cmds, px, py, 5.5f * sc, col);
                } else {
                    cmdCircle(cmds, px, py, 8 * sc, 0xAA000000);
                    cmdCircle(cmds, px, py, 6.2f * sc, col);
                    cmdCircle(cmds, px, py, 2.2f * sc,
                              m.y == INT32_MIN ? 0x22000000 : 0xFFFFFFFF);
                }
                if (labels < 2) {
                    char lab[96];
                    if (m.y != INT32_MIN)
                        std::snprintf(lab, sizeof(lab), "%s %s Y%d", kKinds[m.kind].name,
                                      fmtDist(dist).c_str(), m.y);
                    else
                        std::snprintf(lab, sizeof(lab), "%s %s", kKinds[m.kind].name,
                                      fmtDist(dist).c_str());
                    const float est = textWidth(lab, 11.5f * sc) + 8 * sc;
                    float lx = std::clamp(px + 10 * sc, areaX, areaX + areaW - est);
                    float ly = std::clamp(py + 8 * sc, areaY, areaY + areaH - 16 * sc);
                    cmdRect(cmds, lx - 3 * sc, ly - 2 * sc, est, 16 * sc, 0x99000000);
                    cmdText(cmds, lx, ly, 11.5f * sc, col, lab);
                    ++labels;
                }
                ++shown;
            }

            for (const auto &u : ups) {
                const double dx = (double)u.x + 0.5 - wx0;
                const double dz = (double)u.z + 0.5 - wz0;
                float px = ccx + (float)(dx * scale * sc);
                float py = ccy + (float)(dz * scale * sc);
                const bool inside = px >= areaX && px <= areaX + areaW &&
                                    py >= areaY && py <= areaY + areaH;
                const float ox = px, oy = py;
                if (!inside) {
                    clampToRect(ccx, ccy, areaX + 8 * sc, areaY + 8 * sc,
                                areaX + areaW - 8 * sc, areaY + areaH - 8 * sc, px, py);
                }
                const double dist = std::sqrt(((double)u.x + 0.5 - pv.x) * ((double)u.x + 0.5 - pv.x) +
                                              ((double)u.z + 0.5 - pv.z) * ((double)u.z + 0.5 - pv.z));
                if (!inside) {
                    const float ang = std::atan2(oy - ccy, ox - ccx);
                    cmdTriangle(cmds, px + std::cos(ang) * 9 * sc, py + std::sin(ang) * 9 * sc,
                                px - std::sin(ang) * 5 * sc, py + std::cos(ang) * 5 * sc,
                                px + std::sin(ang) * 5 * sc, py - std::cos(ang) * 5 * sc, u.color);
                } else {
                    cmdTriangle(cmds, px, py - 8 * sc, px + 7 * sc, py, px, py + 8 * sc, u.color);
                    cmdTriangle(cmds, px, py - 8 * sc, px - 7 * sc, py, px, py + 8 * sc, u.color);
                    cmdCircle(cmds, px, py, 2 * sc, 0xFFFFFFFF);
                }
                if (labels < 3) {
                    char lab[96];
                    if (u.y != INT32_MIN)
                        std::snprintf(lab, sizeof(lab), "%s %s Y%d", u.name.c_str(),
                                      fmtDist(dist).c_str(), u.y);
                    else
                        std::snprintf(lab, sizeof(lab), "%s %s", u.name.c_str(),
                                      fmtDist(dist).c_str());
                    const float est = textWidth(lab, 11.5f * sc) + 8 * sc;
                    float lx = std::clamp(px + 10 * sc, areaX, areaX + areaW - est);
                    float ly = std::clamp(py + 8 * sc, areaY, areaY + areaH - 16 * sc);
                    cmdRect(cmds, lx - 3 * sc, ly - 2 * sc, est, 16 * sc, 0x99000000);
                    cmdText(cmds, lx, ly, 11.5f * sc, u.color, lab);
                    ++labels;
                }
            }
        }
    }

    for (auto it = g_pinSmooth.begin(); it != g_pinSmooth.end();) {
        if (now - it->last > 2000) it = g_pinSmooth.erase(it);
        else ++it;
    }

    if (cfg.list) {
        float ly = barY + barH + (cfg.compass ? 64 * sc : 4 * sc);
        int rows = 0;
        for (const auto &m : res) {
            if (rows >= std::min(5, cfg.maxMarkers)) break;
            const double dx = (double)m.x + 0.5 - pv.x;
            const double dz = (double)m.z + 0.5 - pv.z;
            const double dist = std::hypot(dx, dz);
            const double bearing = bearingTo(dx, dz);
            const double rel = norm180(bearing - playerBearing);
            const char *arrow = std::abs(rel) < 20 ? "^" : (rel > 0 ? ">" : "<");
            char row[192];
            const char *ynote = "";
            char ybuf[48];
            if (cfg.showY) {
                if (m.y != INT32_MIN) {
                    const double dy = (double)m.y - pv.y;
                    std::snprintf(ybuf, sizeof(ybuf), "  Y %d (%+.0f)", m.y, dy);
                } else {
                    std::snprintf(ybuf, sizeof(ybuf), "  Y ?");
                }
                ynote = ybuf;
            }
            std::snprintf(row, sizeof(row), "%s %s  %s%s", arrow, kKinds[m.kind].name,
                          fmtDist(dist).c_str(), ynote);
            cmdText(cmds, barX, ly, 18 * sc, kKinds[m.kind].color, row);
            cmdText(cmds, std::max(barX + 120 * sc, barX + barW - 230 * sc), ly, 14 * sc,
                    0x99FFFFFF, fmtCoord(m, cfg.showY));
            ly += 23 * sc;
            ++rows;
        }
        {
            std::vector<UserPoint> ups;
            {
                std::lock_guard<std::mutex> lk(g_userMu);
                ups = g_userPoints;
            }
            std::sort(ups.begin(), ups.end(), [&](const UserPoint &a, const UserPoint &b) {
                const double da = (a.x - pv.x) * (a.x - pv.x) + (a.z - pv.z) * (a.z - pv.z);
                const double db = (b.x - pv.x) * (b.x - pv.x) + (b.z - pv.z) * (b.z - pv.z);
                return da < db;
            });
            for (const auto &u : ups) {
                if (rows >= std::min(5, cfg.maxMarkers)) break;
                const double dist = std::hypot((double)u.x - pv.x, (double)u.z - pv.z);
                char row[192];
                if (cfg.showY && u.y != INT32_MIN)
                    std::snprintf(row, sizeof(row), "* %s  %s  Y %d (%+.0f)", u.name.c_str(),
                                  fmtDist(dist).c_str(), u.y, (double)u.y - pv.y);
                else
                    std::snprintf(row, sizeof(row), "* %s  %s", u.name.c_str(),
                                  fmtDist(dist).c_str());
                cmdText(cmds, barX, ly, 18 * sc, u.color, row);
                ly += 23 * sc;
                ++rows;
            }
        }
        if (rows == 0) {
            const bool busy = g_doneSerial.load() != g_scanSerial.load();
            cmdText(cmds, barX, ly, 17 * sc, 0xAAFFFFFF,
                    busy ? "正在按种子计算结构…" : "范围内没有启用的结构（调大半径或打开类型）");
        }
    }

    if (!cmds.empty()) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            fileLog("first HUD submit: %zu cmds screen=%dx%d pv=%.1f,%.1f,%.1f yaw=%.1f",
                    cmds.size(), g_screenW, g_screenH, pv.x, pv.y, pv.z, pv.yaw);
        }
        pl::modmenu::submitDrawCommands(kModuleId,
            std::span<const pl::modmenu::DrawCommand>(cmds.data(), cmds.size()));
    } else {
        submitEmpty();
    }
}

void hudTickerMain() {
    while (g_run.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        buildHud();
    }
}

// ---------------------------------------------------------------- hooks
EGLBoolean swapDetour(EGLDisplay d, EGLSurface s) {
    if (d != EGL_NO_DISPLAY && s != EGL_NO_SURFACE) {
        EGLint w = 0, h = 0;
        if (eglQuerySurface(d, s, EGL_WIDTH, &w) && eglQuerySurface(d, s, EGL_HEIGHT, &h)) {
            g_screenW = w;
            g_screenH = h;
        }
    }
    const EGLBoolean r = g_origSwap ? g_origSwap(d, s) : EGL_FALSE;
    buildHud();
    return r;
}

float getFovDetour(void *self, float partial, int enableVariableFov) {
    const float f = g_origGetFov ? g_origGetFov(self, partial, enableVariableFov) : 70.0f;
    if (std::isfinite(f) && f > 1.0f && f < 179.0f) g_gameFov.store(f, std::memory_order_relaxed);
    return f;
}

void *normalTickDetour(void *actor) {
    void *ci = g_client.load(std::memory_order_acquire);
    if (actor && ci && g_getLocalPlayer) {
        void *lp = g_getLocalPlayer(ci);
        if (lp && actor != lp) {
            return g_origNormalTick ? g_origNormalTick(actor) : actor;
        }
    }
    if (actor) applyPlayer(actor);
    return g_origNormalTick ? g_origNormalTick(actor) : actor;
}

void *clientUpdateDetour(void *ci, bool flag) {
    if (ci) {
        g_client.store(ci, std::memory_order_release);
        if (!g_clientSeen.exchange(true)) fileLog("first ClientInstanceUpdate ci=%p", ci);
    }
    void *r = g_origClientUpdate ? g_origClientUpdate(ci, flag) : nullptr;
    updatePlayer(ci);
    return r;
}

constexpr const char *kSigClientUpdate =
    "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 "
    "59 D0 3B D5 ? ? ? 52 F5 03 02 2A";
constexpr const char *kSigGetFov =
    "? ? ? FC ? ? ? 6D ? ? ? A9 ? ? ? F9 ? ? ? A9 ? ? ? 91 08 40 20 1E F4 03 01 2A";
constexpr const char *kSigNormalTick =
    "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 "
    "54 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? 39";
constexpr const char *kSigGetLocalPlayer =
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA ? ? ? 91 ? ? ? F9 "
    "? ? ? 91 ? ? ? F8 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? ? ? ? ? ? "
    "E0 03 1F AA ? ? ? F9 ? ? ? F8 1F 01 09 EB ? ? ? 54 ? ? ? A9 ? ? ? F9 ? ? ? 91 "
    "C0 03 5F D6 ? ? ? ? C0 03 5F D6";

void *g_eglLib = nullptr;
void *g_swapTarget = nullptr;
void *g_clientTarget = nullptr;
void *g_tickTarget = nullptr;
void *g_fovTarget = nullptr;

bool hookEgl() {
    if (g_eglHooked.load()) return true;
    void *lib = dlopen("libEGL.so", RTLD_NOW);
    if (!lib) {
        logLine('W', "dlopen libEGL failed: %s", dlerror());
        fileLog("dlopen libEGL failed: %s", dlerror());
        return false;
    }
    auto fn = reinterpret_cast<void *>(dlsym(lib, "eglSwapBuffers"));
    if (!fn) {
        logLine('W', "dlsym eglSwapBuffers failed");
        fileLog("dlsym eglSwapBuffers failed");
        return false;
    }
    if (pl::memory::hook(fn, reinterpret_cast<void *>(&swapDetour),
                         reinterpret_cast<void **>(&g_origSwap)) != 0 || !g_origSwap) {
        logLine('W', "eglSwapBuffers hook failed");
        fileLog("eglSwapBuffers hook failed");
        return false;
    }
    g_eglLib = lib;
    g_swapTarget = fn;
    g_eglHooked.store(true);
    logLine('I', "eglSwapBuffers hooked");
    fileLog("eglSwapBuffers hooked target=%p", fn);
    return true;
}

bool installGameHooks() {
    if (g_clientHooked.load()) return true;
    const uintptr_t ci = pl::memory::resolveSignature(kSigClientUpdate, "libminecraftpe.so");
    const uintptr_t lp = pl::memory::resolveSignature(kSigGetLocalPlayer, "libminecraftpe.so");
    const uintptr_t tick = pl::memory::resolveSignature(kSigNormalTick, "libminecraftpe.so");
    const uintptr_t fov = pl::memory::resolveSignature(kSigGetFov, "libminecraftpe.so");
    logLine('I', "signatures: ClientInstanceUpdate=0x%zx GetLocalPlayer=0x%zx NormalTick=0x%zx",
            (size_t)ci, (size_t)lp, (size_t)tick);
    fileLog("resolve ci=%p lp=%p tick=%p fov=%p", (void*)ci, (void*)lp, (void*)tick, (void*)fov);

    bool any = false;
    if (lp) g_getLocalPlayer = reinterpret_cast<GetLocalPlayerFn>(lp);
    if (ci && pl::memory::hook(reinterpret_cast<void *>(ci),
                               reinterpret_cast<void *>(&clientUpdateDetour),
                               reinterpret_cast<void **>(&g_origClientUpdate)) == 0 &&
        g_origClientUpdate) {
        g_clientTarget = reinterpret_cast<void *>(ci);
        any = true;
        fileLog("ClientInstanceUpdate hook ok");
    } else {
        fileLog("ClientInstanceUpdate hook FAILED");
    }
    if (tick && pl::memory::hook(reinterpret_cast<void *>(tick),
                                 reinterpret_cast<void *>(&normalTickDetour),
                                 reinterpret_cast<void **>(&g_origNormalTick)) == 0 &&
        g_origNormalTick) {
        g_tickTarget = reinterpret_cast<void *>(tick);
        any = true;
        fileLog("NormalTick hook ok");
    } else {
        fileLog("NormalTick hook FAILED");
    }
    if (fov && pl::memory::hook(reinterpret_cast<void *>(fov),
                                reinterpret_cast<void *>(&getFovDetour),
                                reinterpret_cast<void **>(&g_origGetFov)) == 0 &&
        g_origGetFov) {
        g_fovTarget = reinterpret_cast<void *>(fov);
        fileLog("GetFov hook ok");
    } else {
        fileLog("GetFov hook FAILED");
    }
    if (!any) return false;
    g_clientHooked.store(true);
    logLine('I', "game hooks ready");
    fileLog("game hooks ready any=%d", any ? 1 : 0);
    return true;
}

void uninstallHooks() {
    if (g_clientHooked.exchange(false)) {
        if (g_clientTarget) {
            pl::memory::unhook(g_clientTarget, reinterpret_cast<void *>(&clientUpdateDetour));
            g_clientTarget = nullptr;
        }
        if (g_origNormalTick && g_tickTarget) {
            pl::memory::unhook(g_tickTarget, reinterpret_cast<void *>(&normalTickDetour));
            g_tickTarget = nullptr;
            g_origNormalTick = nullptr;
        }
        if (g_origGetFov && g_fovTarget) {
            pl::memory::unhook(g_fovTarget, reinterpret_cast<void *>(&getFovDetour));
            g_fovTarget = nullptr;
            g_origGetFov = nullptr;
        }
    }
    if (g_eglHooked.exchange(false) && g_swapTarget) {
        pl::memory::unhook(g_swapTarget, reinterpret_cast<void *>(&swapDetour));
        g_swapTarget = nullptr;
    }
}

bool libraryMapped() {
    std::ifstream f("/proc/self/maps");
    std::string line;
    while (std::getline(f, line)) {
        if (line.find("libminecraftpe.so") != std::string::npos) return true;
    }
    return false;
}

void *watcherMain(void *) {
    // The launcher enables mods long before the player starts a world, so the
    // game image may appear minutes later. Never give up while the mod is on.
    uint64_t lastNote = 0;
    uint64_t lastAttempt = 0;
    while (g_run.load(std::memory_order_acquire)) {
        if (libraryMapped()) {
            const uint64_t now = nowMs();
            if (now - lastAttempt > 1000) {
                lastAttempt = now;
                if (installGameHooks()) {
                    fileLog("game hooks installed after %.1fs", now / 1000.0);
                    return nullptr;
                }
            }
        } else {
            const uint64_t now = nowMs();
            if (now - lastNote > 30000) {
                lastNote = now;
                fileLog("waiting for libminecraftpe.so ...");
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return nullptr;
}

// ---------------------------------------------------------------- menu
void toggleKind(int kind, bool on);
const char *boolStr(bool v) { return v ? "true" : "false"; }

void registerMenu(const std::string &modId) {
    using namespace pl::modmenu;
    Settings s;
    {
        std::lock_guard<std::mutex> lk(g_cfgMu);
        s = g_cfg;
    }
    ModuleBuilder b(kModuleId, "种子结构罗盘");
    if (!modId.empty()) b.modId(modId);
    b.description("按种子离线计算结构位置：有精确 Y 的投到屏幕路径点并显示高度差，无 Y 的以指南针方位+距离显示。")
        .defaultEnabled(true)
        .hideInHudEditor(true)
        .config("seed", "种子（64 位数字）", ConfigType::Text, s.seedText)
        .config("dim", "维度 0主世界/1下界/2末地", ConfigType::SliderInt,
                std::to_string(s.dim), "0", "2")
        .config("radius", "扫描半径（格）", ConfigType::SliderInt,
                std::to_string(s.radius), "256", "8192")
        .config("markers", "指南针最多标记", ConfigType::SliderInt,
                std::to_string(s.maxMarkers), "1", "10")
        .config("compass", "显示指南针条", ConfigType::Toggle, boolStr(s.compass))
        .config("list", "显示结构列表", ConfigType::Toggle, boolStr(s.list))
        .config("show_y", "显示 Y 与高度差", ConfigType::Toggle, boolStr(s.showY))
        .config("minimap", "LeviMap 式路径点面板", ConfigType::Toggle, boolStr(s.minimap))
        .config("map_size", "面板边长", ConfigType::SliderInt, std::to_string(s.mapSize), "160", "620")
        .config("map_x", "面板 X（-1=右侧）", ConfigType::SliderInt, std::to_string(s.mapX), "-1", "3000")
        .config("map_y", "面板 Y", ConfigType::SliderInt, std::to_string(s.mapY), "0", "1200")
        .config("map_scale", "比例（% 像素/格）", ConfigType::SliderInt,
                std::to_string(s.mapScale), "5", "200")
        .config("world_pins", "3D 投影路径点（实验）", ConfigType::Toggle, boolStr(s.worldPins))
        .config("fov", "垂直视野 FOV（投影用）", ConfigType::SliderInt,
                std::to_string(s.fov), "30", "110")
        .config("ui_scale", "界面缩放（%）", ConfigType::SliderInt,
                std::to_string(s.uiScale), "50", "300")
        .config("bar_x", "指南针 X（-1=居中）", ConfigType::SliderInt,
                std::to_string(s.barX), "-1", "2000")
        .config("bar_y", "指南针 Y", ConfigType::SliderInt,
                std::to_string(s.barY), "0", "1200")
        .config("t_village", "村庄", ConfigType::Toggle,
                boolStr(s.mask & (1u << SM_VILLAGE)))
        .config("t_temple", "沙漠/丛林神殿", ConfigType::Toggle,
                boolStr(s.mask & ((1u << SM_DESERT_TEMPLE) | (1u << SM_JUNGLE_TEMPLE))))
        .config("t_hut", "女巫小屋/雪屋", ConfigType::Toggle,
                boolStr(s.mask & ((1u << SM_SWAMP_HUT) | (1u << SM_IGLOO))))
        .config("t_monument", "海底神殿", ConfigType::Toggle,
                boolStr(s.mask & (1u << SM_MONUMENT)))
        .config("t_mansion", "林地府邸", ConfigType::Toggle,
                boolStr(s.mask & (1u << SM_MANSION)))
        .config("t_outpost", "掠夺者前哨", ConfigType::Toggle,
                boolStr(s.mask & (1u << SM_OUTPOST)))
        .config("t_portal", "废弃传送门", ConfigType::Toggle,
                boolStr(s.mask & (1u << SM_RUINED_PORTAL)))
        .config("t_ancient", "远古城市", ConfigType::Toggle,
                boolStr(s.mask & (1u << SM_ANCIENT_CITY)))
        .config("t_trial", "试炼密室", ConfigType::Toggle,
                boolStr(s.mask & (1u << SM_TRIAL_CHAMBERS)))
        .config("t_nether", "下界要塞/堡垒", ConfigType::Toggle,
                boolStr(s.mask & ((1u << SM_FORTRESS) | (1u << SM_BASTION))))
        .config("t_endcity", "末地城", ConfigType::Toggle,
                boolStr(s.mask & (1u << SM_END_CITY)))
        .config("t_treasure", "埋藏宝藏/沉船", ConfigType::Toggle,
                boolStr(s.mask & ((1u << SM_TREASURE) | (1u << SM_SHIPWRECK))))
        .config("t_mineshaft", "废弃矿井/要塞", ConfigType::Toggle,
                boolStr(s.mask & ((1u << SM_MINESHAFT) | (1u << SM_STRONGHOLD))))
        .onToggle([](std::string_view, bool enabled) {
            // Do NOT call into the menu bridge from here: onToggle may run while
            // the bridge already holds its module mutex.
            g_enabled.store(enabled, std::memory_order_relaxed);
            g_dirty.store(true);
            wakeWorker();
            logLine('I', "menu enabled=%d", enabled ? 1 : 0);
        })
        .onConfigChanged([](std::string_view, std::string_view key, std::string_view value) {
            const std::string k(key), v(value);
            bool structural = false;
            {
                std::lock_guard<std::mutex> lk(g_cfgMu);
                if (k == "seed") {
                    g_cfg.seedText = v;
                    g_cfg.seed = parseSeed(v);
                    structural = true;
                } else if (k == "dim") {
                    g_cfg.dim = std::clamp(std::atoi(v.c_str()), 0, 2);
                    structural = true;
                } else if (k == "radius") {
                    g_cfg.radius = std::clamp(std::atoi(v.c_str()), 256, 8192);
                    structural = true;
                } else if (k == "markers") {
                    g_cfg.maxMarkers = std::clamp(std::atoi(v.c_str()), 1, 10);
                } else if (k == "compass") {
                    g_cfg.compass = (v == "true" || v == "1");
                } else if (k == "list") {
                    g_cfg.list = (v == "true" || v == "1");
                } else if (k == "show_y") {
                    g_cfg.showY = (v == "true" || v == "1");
                } else if (k == "world_pins") {
                    g_cfg.worldPins = (v == "true" || v == "1");
                } else if (k == "minimap") {
                    g_cfg.minimap = (v == "true" || v == "1");
                } else if (k == "map_size") {
                    g_cfg.mapSize = std::clamp(std::atoi(v.c_str()), 160, 620);
                } else if (k == "map_x") {
                    g_cfg.mapX = std::clamp(std::atoi(v.c_str()), -1, 3000);
                } else if (k == "map_y") {
                    g_cfg.mapY = std::clamp(std::atoi(v.c_str()), 0, 1200);
                } else if (k == "map_scale") {
                    g_cfg.mapScale = std::clamp(std::atoi(v.c_str()), 5, 200);
                } else if (k == "fov") {
                    g_cfg.fov = std::clamp(std::atoi(v.c_str()), 30, 110);
                } else if (k == "ui_scale") {
                    g_cfg.uiScale = std::clamp(std::atoi(v.c_str()), 50, 300);
                } else if (k == "bar_x") {
                    g_cfg.barX = std::clamp(std::atoi(v.c_str()), -1, 4000);
                } else if (k == "bar_y") {
                    g_cfg.barY = std::clamp(std::atoi(v.c_str()), 0, 2000);
                } else if (k == "t_village") {
                    toggleKind(SM_VILLAGE, v == "true" || v == "1"); structural = true;
                } else if (k == "t_temple") {
                    toggleKind(SM_DESERT_TEMPLE, v == "true" || v == "1");
                    toggleKind(SM_JUNGLE_TEMPLE, v == "true" || v == "1"); structural = true;
                } else if (k == "t_hut") {
                    toggleKind(SM_SWAMP_HUT, v == "true" || v == "1");
                    toggleKind(SM_IGLOO, v == "true" || v == "1"); structural = true;
                } else if (k == "t_monument") {
                    toggleKind(SM_MONUMENT, v == "true" || v == "1"); structural = true;
                } else if (k == "t_mansion") {
                    toggleKind(SM_MANSION, v == "true" || v == "1"); structural = true;
                } else if (k == "t_outpost") {
                    toggleKind(SM_OUTPOST, v == "true" || v == "1"); structural = true;
                } else if (k == "t_portal") {
                    toggleKind(SM_RUINED_PORTAL, v == "true" || v == "1"); structural = true;
                } else if (k == "t_ancient") {
                    toggleKind(SM_ANCIENT_CITY, v == "true" || v == "1"); structural = true;
                } else if (k == "t_trial") {
                    toggleKind(SM_TRIAL_CHAMBERS, v == "true" || v == "1"); structural = true;
                } else if (k == "t_nether") {
                    toggleKind(SM_FORTRESS, v == "true" || v == "1");
                    toggleKind(SM_BASTION, v == "true" || v == "1"); structural = true;
                } else if (k == "t_endcity") {
                    toggleKind(SM_END_CITY, v == "true" || v == "1"); structural = true;
                } else if (k == "t_treasure") {
                    toggleKind(SM_TREASURE, v == "true" || v == "1");
                    toggleKind(SM_SHIPWRECK, v == "true" || v == "1"); structural = true;
                } else if (k == "t_mineshaft") {
                    toggleKind(SM_MINESHAFT, v == "true" || v == "1");
                    toggleKind(SM_STRONGHOLD, v == "true" || v == "1"); structural = true;
                }
                if (g_cfg.mask == 0) g_cfg.mask = defaultMask();
            }
            if (k == "dim") loadUserWaypoints();
            if (structural) {
                g_dirty.store(true);
                g_configEpoch.fetch_add(1);
                wakeWorker();
            }
            saveConfig();
            logLine('I', "cfg %s=%s", k.c_str(), v.c_str());
        });
    const bool ok = b.registerModule();
    if (ok) g_menuRegistered.store(true);
    logLine(ok ? 'I' : 'W', "menu register=%d modId=%s", ok ? 1 : 0, modId.c_str());
}

void toggleKind(int kind, bool on) {
    if (on) g_cfg.mask |= (1u << kind);
    else g_cfg.mask &= ~(1u << kind);
}

} // namespace

struct SeedMapMod {
    static SeedMapMod &instance() {
        static SeedMapMod mod;
        return mod;
    }

    bool load(pl::mod::ModContext &ctx) {
        g_modRoot = ctx.modRootPath();
        g_cfgPath = (ctx.modRootPath() / "seedmap.cfg").string();
        g_fileLogPath = (ctx.modRootPath() / "seedmap.log").string();
        fileLog("load %s v%s root=%s", ctx.name().c_str(),
                ctx.info().version.c_str(), ctx.modRootPath().string().c_str());
        loadConfig();
        saveConfig();
        loadUserWaypoints();
        logLine('I', "load %s v%s root=%s seed=%s",
                ctx.name().c_str(), ctx.info().version.c_str(),
                ctx.modRootPath().string().c_str(), g_cfg.seedText.c_str());
        registerMenu(ctx.id());
        {
            using namespace pl::modmenu;
            ButtonBuilder bb("seedmap_addwp", "添加路径点");
            if (!ctx.id().empty()) bb.modId(ctx.id());
            bb.label("+WP")
                .behavior(ButtonBehavior::Click)
                .defaultVisible(true)
                .stylePreset(ButtonStylePreset::Keycap)
                .onEvent([](std::string_view, ButtonEvent ev, float) {
                    if (ev == ButtonEvent::Click) addUserWaypoint();
                });
            const bool bok = bb.registerButton();
            fileLog("add button register=%d", bok ? 1 : 0);
        }
        return true;
    }

    bool enable(pl::mod::ModContext &ctx) {
        g_enabled.store(true);
        if (!g_menuRegistered.load()) registerMenu(ctx.id());
        if (!g_run.exchange(true)) {
            g_worker = std::thread(workerMain);
            g_watcher = std::thread(watcherMain, nullptr);
            g_hudTicker = std::thread(hudTickerMain);
        }
        hookEgl();
        logLine('I', "enable");
        fileLog("enable egl=%d", g_eglHooked.load() ? 1 : 0);
        buildStatusPanel();
        return true;
    }

    bool disable(pl::mod::ModContext &) {
        g_enabled.store(false);
        submitEmpty();
        g_run.store(false);
        wakeWorker();
        if (g_worker.joinable()) g_worker.join();
        if (g_watcher.joinable()) g_watcher.join();
        if (g_hudTicker.joinable()) g_hudTicker.join();
        uninstallHooks();
        logLine('I', "disable");
        return true;
    }

    bool unload(pl::mod::ModContext &) {
        g_run.store(false);
        wakeWorker();
        if (g_worker.joinable()) g_worker.join();
        if (g_watcher.joinable()) g_watcher.join();
        if (g_hudTicker.joinable()) g_hudTicker.join();
        uninstallHooks();
        return true;
    }
};

} // namespace seedmap

PL_REGISTER_MOD(seedmap::SeedMapMod, seedmap::SeedMapMod::instance())
